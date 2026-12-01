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

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <vector>

#include <SDL2/SDL.h>

#include "B2Coop.h"
#include "CoopLook.h"
#include "CoopNews.h"
#include "CoopTrade.h"
#include "ModNuzlocke.h"
#include "NDS.h"
#include "GPU.h"
#include "NDSCart.h"

using namespace melonDS;

namespace
{

// ---------------------------------------------------------------------------
// Game knowledge.  Black 2 and White 2 share these layouts in every region;
// only the static addresses move, so those are found by signature and the
// Pokémon Noire 2 (IREF) values are merely tried first.
// ---------------------------------------------------------------------------

// NNS_G3dGlb, NitroSystem's global 3D state: a packed GX command word, then
// the parameters it uploads: matrix mode, projection, matrix mode, camera.
const u32 kGlbCmd = 0x17101610;     // MTX_MODE, MTX_LOAD_4x4, MTX_MODE, MTX_LOAD_4x3
const u32 kGlbProj = 0x08;          // MtxFx44, row-vector convention
const u32 kGlbCamMode = 0x48;       // GX_MTXMODE_POSITION_VECTOR (2)
const u32 kGlbCam = 0x4C;           // MtxFx43
const u32 kKnownGlb = 0x02143A2C;

// Game system block.  A static pointer P holds it and the block's +4 field
// points back at P+8: that pair is the signature used to find P.
const u32 kSysFieldMap = 0x14;      // field map object, null outside the overworld
const u32 kSysEvent = 0x18;         // the event running (a dialogue, the menu, a door...), null when the player is free

// The palette indices of the heroes' clothes (bit i: index i), to recolour them (CoopLook.h).
const u16 kOutfitMatis = 0x00BA;     // 1, 3, 4, 5, 7: the cap and the jacket
const u16 kOutfitMei = 0x1078;       // 3, 4, 5, 6, 12: the visor, the shorts, the sleeves
const u32 kKnownSysPtr = 0x02141114;

// Overworld sprites (a/0/4/8).  The Black 2 / White 2 heroes walk and run with
// sets 209 (Nate) and 218 (Rosa); sets 7 and 10 are the first game's heroes,
// also 24 frames, which is why the indices are checked rather than searched
// from the start.  Frames: dir*3 + {still, step A, step B} walking, 12 + the
// same running; dir 0 up, 1 down, 2 left, 3 right.
const char* kSpriteNarc = "a/0/4/8";
const int kHeroFrames = 24;
// Bicycle sets (16 frames, the first 12 laid out like walking: dir*3 + {still,
// pedal A, pedal B}).
const int kBikeFrames = 16;
// The hero's other pictures follow its walking set, in the same order for both heroes: the
// bicycle, then surfing, fishing and the like (209 to 217, 218 to 226), all with the hero's
// own palette.  The game uploads a set's whole texel block to the 3D texture memory, and the
// palette to the texture palette memory: that is where the look is changed (applyLook).
const int kHeroStates = 9;

// What differs between the two pairs of games of the generation.  Black and White keep the
// trainer's location and data 4 bytes before Black 2 and White 2 in the system block
// (measured in Pokémon Noire, IRBF, 2026-11-11: zone at +0x1C0, the name at +0x1E0, the
// sex at +0x1FD), and their heroes in other sprite sets; the look (the other hero's pictures,
// the clothes' colours) is only known for Black 2 and White 2.
struct Layout
{
    const char* name;           // for the message at the start
    const char* spriteNarc;     // the overworld sprites
    int heroTextures;           // a hero set's pictures: the first 24 are the walking and running frames
    u32 sysLocation;            // zone u16, position VecFx32 at +4, facing angle u16 at +0x18
    u32 sysGender;              // trainer gender: 0 boy, 1 girl
    u32 heroSet[2];             // walking and running, 24 frames
    u32 bikeSet[2];
    u16 outfit[2];              // the palette indices of the clothes (bit i: index i)
    int states;                 // the hero's sets swapped for the look (0: no look)
    bool searchHeroes;          // another revision: the heroes looked for after the first game's
    uint32_t family;            // CoopTrade: games that hold the same Pokémon
    // HeartGold and SoulSilver (generation 4): no system block but the FieldSystem
    // (pret/pokeheartgold field_system.h), the hero's pictures named "hero.1" to "hero.32" and
    // stored in the order of their names, 4 a direction (still, step, still, step), walking then
    // running: `frameOrder` picks the 24 frames of the layout above from them (by number - 1).
    bool gen4;
    const u8* frameOrder;
    const struct FieldOffsets* fs;  // generation 4: where things are in its FieldSystem
    // Generation 4: the heroes' sets are also known by the names of their pictures ("hero.1"),
    // looked for when the set at heroSet is not theirs (another revision, a modified game).
    const char* heroNames[2];
};

// Generation 4: the FieldSystem's MapObjectManager points back at it (+0x128), the avatar has
// the player's map object (id 0xFF, facing +0x28, position fx32 +0x70), the location starts
// with the map's number.  Platinum (pret/pokeplatinum field_system.h, player_avatar.h) keeps
// them 4 bytes before HeartGold and has no text box flag (a script running is enough).
struct FieldOffsets
{
    u32 location, mapObjects, avatar, running;
    u32 textbox;                // byte whose bit 6 is set while a text box is open, 0: none
    u32 avatarGender;
    u32 avatarObject;           // the PlayerAvatar's map object
    // The game's hero next to a partner drawn with the billboard of the other games: Platinum
    // draws its heroes larger and lower (measured side by side in CPUE, a ghost on the same row).
    float heroScale, heroDrop;  // size factor, feet lower by this many pixels of a 32-pixel frame
    u16 linkRooms[6];           // maps where the game shows the linked players itself, 0 ends
    // REJOINDRE: the map's events (counts, then the pointers: warps at +0x18, 12 bytes each:
    // x, z, map, warp) and the LandDataManager (the 4 loaded blocks' terrain at +0x90, the
    // block the player is in at +0xAC), measured in CPUE and IPKF.
    u32 mapEvents, landData;
};
const FieldOffsets kFsHeartGold = { 0x20, 0x3C, 0x40, 0x6C, 0xD2, 0x1C, 0x30, 1.f, 0.f, { 2, 3, 4, 5, 0, 0 }, 0x14, 0x2C };
// Underground 2, colosseums 332 and 333, record mixing 410, Union Room 466
// (pokeplatinum generated/map_headers.txt).
const FieldOffsets kFsPlatinum = { 0x1C, 0x38, 0x3C, 0x68, 0, 0x20, 0x30, 1.14f, 2.6f, { 2, 332, 333, 410, 466, 0 }, 0x14, 0x28 };
// Diamond and Pearl (pret/pokediamond field_system.h, player_avatar.h): no field between the
// location and the camera, so the rest 4 bytes before Platinum (the signpost +0x60 there, +0x64
// in Platinum); the avatar's sex +0x1C, its map object +0x2C.  The same maps as Platinum for the
// link rooms (constants/maps.h), the same engine for the heroes' drawing.
const FieldOffsets kFsDiamond = { 0x1C, 0x34, 0x38, 0x64, 0, 0x1C, 0x2C, 1.14f, 2.6f, { 2, 332, 333, 410, 466, 0 }, 0x14, 0x24 };
const Layout kBlack2 = { "Noire 2", kSpriteNarc, kHeroFrames, 0x1C4, 0x201, { 209, 218 }, { 210, 219 }, { kOutfitMatis, kOutfitMei }, kHeroStates, true, 0x00050002, false, nullptr, nullptr, { nullptr, nullptr } };
// Black's sets (a/0/4/9): 6 and 9 the heroes (32 pictures, the last 8 empty), 7 and 10 their bicycles.
const Layout kBlack = { "Noire", "a/0/4/9", 32, 0x1C0, 0x1FD, { 6, 9 }, { 7, 10 }, { 0, 0 }, 0, false, 0x00050001, false, nullptr, nullptr, { nullptr, nullptr } };
// HeartGold (IPK) and SoulSilver (IPG): Ethan 69 and Lyra 70 in a/0/8/1 (measured in IPKF,
// 2026-11-11); no bicycle set known (a cycling partner is drawn running).
const u8 kGen4Frames[24] = { 0, 1, 3, 4, 5, 7, 8, 9, 11, 12, 13, 15, 16, 17, 19, 20, 21, 23, 24, 25, 27, 28, 29, 31 };
const Layout kHeartGold = { "HeartGold et SoulSilver", "a/0/8/1", 32, 0, 0, { 69, 70 }, { 0xFFFF, 0xFFFF }, { 0, 0 }, 0, false, 0x00040003, true, kGen4Frames, &kFsHeartGold, { "hero", "heroine" } };
// Platinum (CPU): Lucas and Dawn in their Platinum clothes, sets 90 and 91 of
// data/mmodel/mmodel.narc ("pl_boy01c", "pl_girl01c", 32 pictures, measured in CPUE).
const Layout kPlatinum = { "Platine", "data/mmodel/mmodel.narc", 32, 0, 0, { 90, 91 }, { 0xFFFF, 0xFFFF }, { 0, 0 }, 0, false, 0x00040002, true, kGen4Frames, &kFsPlatinum, { "pl_boy01c", "pl_girl01c" } };
// Diamond (ADA) and Pearl (APA): Lucas and Dawn as "hero" and "heroine" in data/mmodel/mmodel.narc
// (the set the names give; the same family as Platinum's heroes, found the same way).
const Layout kDiamond = { "Diamant et Perle", "data/mmodel/mmodel.narc", 32, 0, 0, { 0xFFFF, 0xFFFF }, { 0xFFFF, 0xFFFF }, { 0, 0 }, 0, false, 0x00040001, true, kGen4Frames, &kFsDiamond, { "hero", "heroine" } };
const Layout* gL = &kBlack2;
// Zone headers (a/0/1/2): 48-byte entries, map matrix id at +4.  Matrix 0 is
// the Unova overworld, where coordinates are global across zones.
const char* kZoneNarc = "a/0/1/2";
// Zone type of the link rooms (Union Room 422, the two- and four-player
// colosseums 150 and 151): the game shows linked players there itself (co-op
// cable, CoopCable.h), so no partner sprites.
const u8 kLinkRoomZoneType = 6;

// Billboard edge in world units.  A hero is 32 pixels tall on screen with the
// default overworld camera (distance 233.9 units, cot(fov/2) = 2.754).
const float kBillboardUnits = 32.f * 233.93f / (96.f * 2.7539f);

const int kDelayMs = 100;           // playback delay that absorbs network jitter
const u32 kTimeoutMs = 6000;        // no frame for this long: partner gone

// ---------------------------------------------------------------------------
// Little helpers
// ---------------------------------------------------------------------------

u16 rd16(const u8* p) { return (u16)(p[0] | (p[1] << 8)); }
u32 rd32(const u8* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((u32)p[3] << 24); }
void wr16(u8* p, u16 v) { p[0] = v & 0xFF; p[1] = v >> 8; }
void wr32(u8* p, u32 v) { p[0] = v & 0xFF; p[1] = (v >> 8) & 0xFF; p[2] = (v >> 16) & 0xFF; p[3] = v >> 24; }

bool isRamPtr(u32 v) { return v >= 0x02000000 && v < 0x02400000 && (v & 3) == 0; }

u32 ram32(NDS* nds, u32 a) { return *(u32*)&nds->MainRAM[a & nds->MainRAMMask & ~3u]; }
u16 ram16(NDS* nds, u32 a) { return *(u16*)&nds->MainRAM[a & nds->MainRAMMask & ~1u]; }
u8 ram8(NDS* nds, u32 a) { return nds->MainRAM[a & nds->MainRAMMask]; }

// ---------------------------------------------------------------------------
// Cart file system: NDS file name table, NARC archives, NSBTX textures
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

bool narcFiles(const Blob& f, std::vector<Blob>& out)
{
    out.clear();
    if (f.len < 0x10 || memcmp(f.data, "NARC", 4)) return false;
    u32 off = rd16(f.data + 0x0C);
    if (off + 12 > f.len || memcmp(f.data + off, "BTAF", 4)) return false;
    u32 fatbSize = rd32(f.data + off + 4);
    u32 count = rd16(f.data + off + 8);
    if ((u64)off + 12 + count * 8 > f.len) return false;
    const u8* ents = f.data + off + 12;
    off += fatbSize;
    if (off + 8 > f.len || memcmp(f.data + off, "BTNF", 4)) return false;
    off += rd32(f.data + off + 4);
    if (off + 8 > f.len || memcmp(f.data + off, "GMIF", 4)) return false;
    u32 dataOff = off + 8;
    for (u32 i = 0; i < count; i++)
    {
        u32 s = rd32(ents + i * 8), e = rd32(ents + i * 8 + 4);
        if (e < s || (u64)dataOff + e > f.len) return false;
        out.push_back({ f.data + dataOff + s, e - s });
    }
    return true;
}

// NitroSystem resource dictionary: [rev][count][size u16][u16][entries offset u16]...
bool readDict(const u8* base, u32 avail, u32 off, u32& count, const u8*& entries, u32& entrySize)
{
    if ((u64)off + 8 > avail) return false;
    count = base[off + 1];
    u32 dataOff = off + rd16(base + off + 6);
    if ((u64)dataOff + 4 > avail) return false;
    entrySize = rd16(base + dataOff);
    entries = base + dataOff + 4;
    return (u64)dataOff + 4 + (u64)count * entrySize <= avail;
}

struct Texture { u32 w = 0, h = 0; std::vector<u32> argb; std::vector<u8> index; std::vector<u16> palette; std::string name; };

// Palettised NSBTX textures to ARGB (0 = transparent), first palette.
bool decodeBtx0(const Blob& f, std::vector<Texture>& out)
{
    out.clear();
    if (f.len < 0x14 || memcmp(f.data, "BTX0", 4)) return false;
    u32 tex0 = rd32(f.data + 0x10);
    if ((u64)tex0 + 0x3C > f.len || memcmp(f.data + tex0, "TEX0", 4)) return false;
    const u8* t = f.data + tex0;
    u32 tn = f.len - tex0;
    u32 texDict = rd16(t + 0x0E), texData = rd32(t + 0x14);
    u32 palDict = rd32(t + 0x34), palData = rd32(t + 0x38);
    u32 tcount, tsize, pcount, psize;
    const u8* tent;
    const u8* pent;
    if (!readDict(t, tn, texDict, tcount, tent, tsize) || tsize < 4) return false;
    if (!readDict(t, tn, palDict, pcount, pent, psize) || psize < 2 || pcount < 1) return false;
    u32 palOff = palData + ((u32)rd16(pent) << 3);
    // The names (16 bytes each) follow the entries.
    const u8* names = tent + tcount * tsize;
    const bool named = (u64)(names - t) + 16ull * tcount <= tn;
    for (u32 i = 0; i < tcount; i++)
    {
        u32 param = rd32(tent + i * tsize);
        u32 off = texData + ((param & 0xFFFF) << 3);
        u32 w = 8u << ((param >> 20) & 7), h = 8u << ((param >> 23) & 7);
        u32 fmt = (param >> 26) & 7;
        bool transp = ((param >> 29) & 1) != 0;
        u32 bpp = (fmt == 2) ? 2 : (fmt == 3) ? 4 : (fmt == 4) ? 8 : 0;
        if (!bpp) return false;
        if ((u64)off + (u64)w * h * bpp / 8 > tn || (u64)palOff + (2u << bpp) > tn) return false;
        Texture tx;
        tx.w = w; tx.h = h;
        if (named) tx.name.assign((const char*)names + 16 * i, strnlen((const char*)names + 16 * i, 16));
        tx.argb.assign(w * h, 0);
        tx.index.assign(w * h, 0);
        for (u32 i = 0; i < (1u << bpp); i++) tx.palette.push_back(rd16(t + palOff + i * 2));
        for (u32 px = 0; px < w * h; px++)
        {
            u32 bit = px * bpp;
            u32 idx = (t[off + (bit >> 3)] >> (bit & 7)) & ((1u << bpp) - 1);
            tx.index[px] = (u8)idx;
            if (idx == 0 && transp) { tx.index[px] = 0xFF; continue; }
            u16 c = rd16(t + palOff + idx * 2);
            u32 r = (c & 31) * 255 / 31, g = ((c >> 5) & 31) * 255 / 31, b = ((c >> 10) & 31) * 255 / 31;
            tx.argb[px] = 0xFF000000 | (r << 16) | (g << 8) | b;
        }
        out.push_back(std::move(tx));
    }
    return true;
}

// A set as the game uploads it: its whole texel block, and its palette (16 colours).
struct RawSet
{
    std::vector<u8> texels;
    u16 palette[16] = {};
    bool ok() const { return !texels.empty(); }
};

bool rawBtx0(const Blob& f, RawSet& out)
{
    out = RawSet();
    if (f.len < 0x14 || memcmp(f.data, "BTX0", 4)) return false;
    u32 tex0 = rd32(f.data + 0x10);
    if ((u64)tex0 + 0x3C > f.len || memcmp(f.data + tex0, "TEX0", 4)) return false;
    const u8* t = f.data + tex0;
    u32 tn = f.len - tex0;
    u32 texSize = (u32)rd16(t + 0x0C) << 3, texData = rd32(t + 0x14);
    u32 palDict = rd32(t + 0x34), palData = rd32(t + 0x38);
    u32 pcount, psize;
    const u8* pent;
    if (!readDict(t, tn, palDict, pcount, pent, psize) || psize < 2 || pcount < 1) return false;
    u32 palOff = palData + ((u32)rd16(pent) << 3);
    if (texSize < 512 || (u64)texData + texSize > tn || (u64)palOff + 32 > tn) return false;
    out.texels.assign(t + texData, t + texData + texSize);
    for (int i = 0; i < 16; i++) out.palette[i] = rd16(t + palOff + i * 2);
    return true;
}

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

// Frames of 32x32 as the game has them: palette indices (0xFF transparent) and their palette.
struct SpriteSet
{
    std::vector<u8> index;
    std::vector<u16> palette;
    bool empty() const { return index.empty(); }
};

struct Assets
{
    bool tried = false;
    bool ok = false;
    SpriteSet hero[2];              // [gender]: kHeroFrames frames
    SpriteSet bike[2];              // [gender]: kBikeFrames frames (may be missing)
    // ARGB frames for a set, a sex and an outfit colour (CoopLook.h), made when first needed.
    std::map<u32, std::vector<u32>> argb;
    // The heroes' sets as the game uploads them, to show the other hero (applyLook); a set that
    // one hero lacks, or of another size, is left out for both.  All start with a 32x32 frame:
    // the 8 bytes at `probe` in it tell the sets apart.
    RawSet raw[2][kHeroStates];
    u32 probe = 0;
    u64 probeValue[2][kHeroStates] = {};
    bool canSwap = false;           // the walking sets can be swapped: the sex can be a look
    std::vector<u16> zoneMatrix;
    std::vector<u8> zoneType;       // header byte 0
};

struct Local
{
    bool valid = false;
    bool field = false;             // overworld shown on the top screen
    u16 zone = 0;
    s32 x = 0, y = 0, z = 0;        // fx32
    u8 dir = 1;
    u8 gender = 0;
    u8 motion = 0;                  // 0 still, 1 walk, 2 run, 3 faster
    bool onBike = false;            // latched: set at cycling speed, cleared by a walk or a run
    float speedHist[4] = {0, 0, 0, 0};
    int speedPos = 0;
    bool havePrev = false;
    s32 px = 0, pz = 0;
};

struct Cam
{
    bool valid = false;
    float proj[16];
    float cam[12];
};

struct Sample
{
    u32 senderMs;
    s32 x, y, z;
    u16 zone;
    u8 dir, motion, flags;
};

struct Remote
{
    bool active = false;
    char name[24] = "";
    u32 lastRxMs = 0;
    std::deque<Sample> samples;
    std::deque<s32> offsets;
    s32 offsetMin = 0;
    bool havePos = false;
    float x = 0, y = 0, z = 0;
    float phase = 0;
    u16 zone = 0;
    u8 dir = 1, motion = 0, flags = 0;
    u16 nearWarp = 0xFFFF;          // the warp of their map nearest to them (REJOINDRE)
};

struct DrawItem
{
    const u32* frame;               // 32x32 ARGB
    float ax, ay;                   // feet anchor on screen
    float scale;
    float depth;
    char name[24];
    int emote = 0;                  // the bubble over the head (CoopTrade.h), 0: none
};

struct Coop
{
    bool active = false;
    NDS* nds = nullptr;                 // emulation thread
    u16 nearWarp = 0xFFFF;              // the warp of our map nearest to us, sent to the others
    // REJOINDRE (generations 4 and 5): the maps this player has been to, and the trip under way.
    std::vector<u16> visited;
    std::string visitedPath;
    bool visitedLoaded = false;
    struct
    {
        int frames = 0;                 // the hero walks onto the warp this long
        int wait = 0;                   // then the map change has this long to start
        u8 dir = 0;
        u16 zone = 0;
        s32 x = 0, z = 0;               // where the hero set off (a trip within the same map moves it far)
        u32 warpAt = 0, tileAt = 0;
        u8 warpWas[20] = {};            // the warp written over (12 bytes in generation 4, 20 in 5)
        u32 tileWas = 0;                // the square's attributes (u16 in generation 4, the second word in 5)
        u32 eventsAt = 0;               // generation 5: the zone's events, whose warps were pointed elsewhere
        u16 countWas = 0;
        u32 warpsWas = 0;
    } trip;
    const u8* romPtr = nullptr;
    const Layout* layout = nullptr;     // the game's table when the state was made
    int emotes[9] = {};                 // each role's bubble now, copied from the menu's session
    int myRole = -1;
    Assets assets;
    u32 glb = 0, sysPtr = 0;
    u32 scanCooldown = 0;
    Local local;
    Cam camCur, camPrev;            // field camera of this frame / of the frame on screen
    Cam camGood;                    // last camera that passed the plausibility test
    int badCams = 0;
    u32 lastB2RxMs = 0;             // last presence frame from anyone
    Remote remotes[9];              // roles 1..8; 0 = ghost (debug)
    int ghostDx = 0, ghostDz = 0, ghostFlags = 0;
    bool ghost = false;
    int wantSex = -1, wantColour = 0;   // the look asked for (CoopLook.h), read once a frame
    u32 frame = 0;
    u32 lastSendFrame = 0;
    u16 lastSentZone = 0xFFFF;
    u8 lastSentDir = 0xFF, lastSentMotion = 0xFF, lastSentFlags = 0xFF;
    u16 seq = 0;
    std::deque<std::string> messages;
};
Coop gC;

// The look (CoopLook.h): the panel, and what was changed in the video memory.  It outlives the
// cart's state (gC).
struct TexSite { int bank; u32 off; int k; int sex; int orig; };
struct PalSite { int bank; u32 off; u16 written[16]; };
struct Look
{
    std::mutex mx;                  // the panel is drawn from the interface thread
    CoopLook::Panel panel;
    int shown = -1;                 // the sex shown, for the panel (guarded by mx)
    std::vector<TexSite> tex;       // emulation thread only
    std::vector<PalSite> pal;
};
Look gLook;

std::mutex gDrawMx;
std::vector<DrawItem> gDraw;        // guarded by gDrawMx
u16 gDrawBright = 0;                // MASTER_BRIGHT of the top screen's engine

// Window registers of the top screen's engine: door transitions wipe the
// overworld away with window 0, and the partners must vanish with it.
struct WinState { u32 dispcnt = 0; u8 w0[4] = {}, w1[4] = {}, cnt[4] = {}; };
WinState gDrawWin;                  // guarded by gDrawMx

// Hardware window test: x1 <= x < x2 and y1 <= y < y2, wrapping when x1 > x2.
bool inWindow(const u8* c, int x, int y)
{
    bool inx = (c[0] <= c[1]) ? (x >= c[0] && x < c[1]) : (x >= c[0] || x < c[1]);
    bool iny = (c[2] <= c[3]) ? (y >= c[2] && y < c[3]) : (y >= c[2] || y < c[3]);
    return inx && iny;
}

// Is BG0, the 3D layer the overworld is drawn on, visible at this pixel?
bool bg0Visible(int x, int y)
{
    const WinState& w = gDrawWin;
    if (!(w.dispcnt & 0xE000)) return true;
    if ((w.dispcnt & 0x2000) && inWindow(w.w0, x, y)) return (w.cnt[0] & 1) != 0;
    if ((w.dispcnt & 0x4000) && inWindow(w.w1, x, y)) return (w.cnt[1] & 1) != 0;
    return (w.cnt[2] & 1) != 0;
}

void say(const std::string& s)
{
    if (gC.messages.size() < 8) gC.messages.push_back(s);
}

// ---------------------------------------------------------------------------
// Assets from the running cart
// ---------------------------------------------------------------------------

void loadAssets(const u8* rom, u32 len)
{
    Assets& a = gC.assets;
    a = Assets();
    a.tried = true;

    Blob narcBlob;
    std::vector<Blob> files;
    if (romFindFile(rom, len, gL->spriteNarc, narcBlob) && narcFiles(narcBlob, files))
    {
        // A sprite set: n frames of 32x32 (the first n of `have`).
        auto takeSet = [&](u32 idx, SpriteSet& dst, int n = kHeroFrames, int have = 0) {
            std::vector<Texture> tex;
            if (idx >= files.size() || !decodeBtx0(files[idx], tex) || (int)tex.size() != (have ? have : n)) return false;
            if (gL->frameOrder && have && n == kHeroFrames)
            {
                // By the number in the name ("hero.7" is the 7th), then the layout's 24.
                std::vector<Texture> byNumber(tex.size());
                for (Texture& t : tex)
                {
                    const size_t dot = t.name.rfind('.');
                    const int k = dot == std::string::npos ? 0 : atoi(t.name.c_str() + dot + 1);
                    if (k < 1 || k > (int)tex.size() || byNumber[k - 1].w) return false;
                    byNumber[k - 1] = std::move(t);
                }
                tex.clear();
                for (int f = 0; f < n; f++) tex.push_back(byNumber[gL->frameOrder[f]]);
            }
            tex.resize(n);
            for (const Texture& t : tex) if (t.w != 32 || t.h != 32) return false;
            dst = SpriteSet();
            for (const Texture& t : tex) dst.index.insert(dst.index.end(), t.index.begin(), t.index.end());
            dst.palette = tex[0].palette;
            return true;
        };
        // Generation 4: the set whose pictures are named "<name>.1" to "<name>.32".
        auto named = [&](u32 idx, const char* name) {
            std::vector<Texture> tex;
            if (idx >= files.size() || !decodeBtx0(files[idx], tex) || (int)tex.size() != gL->heroTextures) return false;
            const std::string prefix = std::string(name) + ".";
            for (const Texture& t : tex)
                if (t.name.compare(0, prefix.size(), prefix) != 0) return false;
            return true;
        };
        u32 heroSet[2] = { gL->heroSet[0], gL->heroSet[1] };
        for (int g = 0; g < 2; g++)
        {
            if (!gL->heroNames[g] || named(heroSet[g], gL->heroNames[g])) continue;
            heroSet[g] = 0xFFFF;
            for (u32 i = 0; i < files.size(); i++)
                if (named(i, gL->heroNames[g])) { heroSet[g] = i; break; }
        }
        bool boy = takeSet(heroSet[0], a.hero[0], kHeroFrames, gL->heroTextures);
        bool girl = takeSet(heroSet[1], a.hero[1], kHeroFrames, gL->heroTextures);
        // The look: only with the sets where they are expected.
        if (boy && girl && gL->states > 0)
        {
            for (int k = 0; k < gL->states; k++)
            {
                bool both = true;
                for (int g = 0; g < 2; g++)
                    both = both && gL->heroSet[g] + k < files.size() && rawBtx0(files[gL->heroSet[g] + k], a.raw[g][k]);
                if (!both || a.raw[0][k].texels.size() != a.raw[1][k].texels.size())
                    a.raw[0][k] = a.raw[1][k] = RawSet();
            }
            a.canSwap = a.raw[0][0].ok();
            // The 8 bytes of the first frame that tell the most sets apart.
            int best = -1;
            for (u32 p = 0; p + 8 <= 512; p += 8)
            {
                std::vector<u64> seen;
                for (int g = 0; g < 2; g++)
                    for (int k = 0; k < kHeroStates; k++)
                    {
                        if (!a.raw[g][k].ok()) continue;
                        u64 v;
                        memcpy(&v, &a.raw[g][k].texels[p], 8);
                        if (v && std::find(seen.begin(), seen.end(), v) == seen.end()) seen.push_back(v);
                    }
                if ((int)seen.size() > best) { best = (int)seen.size(); a.probe = p; }
            }
            for (int g = 0; g < 2; g++)
                for (int k = 0; k < kHeroStates; k++)
                    if (a.raw[g][k].ok()) memcpy(&a.probeValue[g][k], &a.raw[g][k].texels[a.probe], 8);
        }
        // Another revision could order the sets differently: the second
        // game's heroes are the next 24-frame sets after the first game's.
        for (u32 i = 13; gL->searchHeroes && i < files.size() && (!boy || !girl); i++)
        {
            if (i == gL->heroSet[0] || i == gL->heroSet[1]) continue;
            if (!boy) boy = takeSet(i, a.hero[0]);
            else if (!girl) girl = takeSet(i, a.hero[1]);
        }
        a.ok = boy && girl;
        // Optional: without them a cycling partner is drawn running.
        for (int g = 0; g < 2; g++)
            if (!takeSet(gL->bikeSet[g], a.bike[g], kBikeFrames)) a.bike[g] = SpriteSet();
    }

    Blob zoneBlob;
    // (Generation 5 only: a/0/1/2 is something else in HeartGold, where a partner is shown on the
    // same map only.)
    if (!gL->gen4 && romFindFile(rom, len, kZoneNarc, zoneBlob) && narcFiles(zoneBlob, files) && !files.empty())
    {
        const Blob& z = files[0];
        for (u32 off = 0; off + 48 <= z.len; off += 48)
        {
            a.zoneMatrix.push_back(rd16(z.data + off + 4));
            a.zoneType.push_back(z.data[off]);
        }
    }

    printf("[B2] sprites %s, %u zones, look %s\n", a.ok ? "ok" : "MISSING", (unsigned)a.zoneMatrix.size(), a.canSwap ? "ok" : "colours only");
    fflush(stdout);
    if (a.ok)
    {
        say(std::string("Co-op ") + gL->name + " actif : rejoins un salon pour voir ton partenaire");
        if (a.canSwap) say("Apparence : maintiens L et R");
    }
    else say("Co-op : sprites introuvables dans la ROM");
}

// ---------------------------------------------------------------------------
// RAM discovery and reading
// ---------------------------------------------------------------------------

bool glbOk(NDS* nds, u32 a)
{
    return a && ram32(nds, a) == kGlbCmd && ram32(nds, a + 4) == 0 && ram32(nds, a + kGlbCamMode) == 2;
}

// Generation 4: the FieldSystem (FieldOffsets above).  Offsets from pret/pokeheartgold and
// pret/pokeplatinum, checked in the lab on IPKF and CPUE.
const u32 kFsTaskman = 0x10;
const u32 kMomBack = 0x128;
const u32 kObjId = 0x08, kObjFacing = 0x28, kObjPos = 0x70;

bool fieldSysOk(NDS* nds, u32 p)
{
    if (!isRamPtr(p)) return false;
    const u32 mom = ram32(nds, p + gL->fs->mapObjects), av = ram32(nds, p + gL->fs->avatar), loc = ram32(nds, p + gL->fs->location);
    if (!isRamPtr(mom) || !isRamPtr(av) || !isRamPtr(loc) || ram32(nds, mom + kMomBack) != p) return false;
    const u32 obj = ram32(nds, av + gL->fs->avatarObject);
    return isRamPtr(obj) && ram32(nds, obj + kObjId) == 0xFF;
}

bool sysPtrOk(NDS* nds, u32 p)
{
    if (!p) return false;
    u32 g = ram32(nds, p);
    return isRamPtr(g) && ram32(nds, g + 4) == p + 8;
}

void discover(NDS* nds)
{
    if (!glbOk(nds, gC.glb))
    {
        gC.glb = 0;
        if (glbOk(nds, kKnownGlb)) gC.glb = kKnownGlb;
        else
            for (u32 a = 0x02000000; a < 0x023FFF00; a += 4)
                if (glbOk(nds, a)) { gC.glb = a; break; }
    }
    if (gL->gen4 && !fieldSysOk(nds, gC.sysPtr))
    {
        gC.sysPtr = 0;
        for (u32 p = 0x02000000; p < 0x023FF000; p += 4)
            if (fieldSysOk(nds, p)) { gC.sysPtr = p; break; }
    }
    else if (!gL->gen4 && !sysPtrOk(nds, gC.sysPtr))
    {
        gC.sysPtr = 0;
        if (sysPtrOk(nds, kKnownSysPtr)) gC.sysPtr = kKnownSysPtr;
        else
            for (u32 p = 0x02004000; p < 0x02200000; p += 4)
                if (sysPtrOk(nds, p)) { gC.sysPtr = p; break; }
    }
    if (gC.glb && gC.sysPtr)
    {
        printf("[B2] G3dGlb at %08X, system pointer at %08X\n", gC.glb, gC.sysPtr);
        fflush(stdout);
    }
}

u8 angleToDir(u16 angle)
{
    // Facing angle: 0 up, 0x4000 left, 0x8000 down, 0xC000 right.
    static const u8 map[4] = { 0, 2, 1, 3 };
    return map[((angle + 0x2000) >> 14) & 3];
}

// The system block (or FieldSystem) of the game is found and still there.
bool sysOk(NDS* nds)
{
    return gL->gen4 ? fieldSysOk(nds, gC.sysPtr) : sysPtrOk(nds, gC.sysPtr);
}

void loadVisited()
{
    if (gC.visitedLoaded) return;
    gC.visitedLoaded = true;
    const char* dir = getenv("POKECOOP_MOD_STATE");
    if (!dir || !*dir) return;
    gC.visitedPath = std::string(dir) + "/lieux_ds.txt";
    if (FILE* f = fopen(gC.visitedPath.c_str(), "rb"))
    {
        unsigned v = 0;
        while (fscanf(f, "%u", &v) == 1)
            if (v < 0x10000) gC.visited.push_back((u16)v);
        fclose(f);
        std::sort(gC.visited.begin(), gC.visited.end());
        gC.visited.erase(std::unique(gC.visited.begin(), gC.visited.end()), gC.visited.end());
    }
}

// A map this player has walked on (REJOINDRE goes only there: nothing of the story is skipped).
void noteVisited(u16 zone)
{
    loadVisited();
    const auto at = std::lower_bound(gC.visited.begin(), gC.visited.end(), zone);
    if (at != gC.visited.end() && *at == zone) return;
    gC.visited.insert(at, zone);
    if (gC.visitedPath.empty()) return;
    const std::string temp = gC.visitedPath + ".tmp";
    if (FILE* f = fopen(temp.c_str(), "wb"))
    {
        for (u16 z : gC.visited) fprintf(f, "%u\n", (unsigned)z);
        if (fclose(f) == 0)
        {
            remove(gC.visitedPath.c_str());
            rename(temp.c_str(), gC.visitedPath.c_str());
        }
    }
}

// Generation 5: the zone's events (EventDataSystem, swan field_eventdata_system.h): the zone u16
// at +0x10, then the counts (furniture, NPCs, warps, triggers), then their arrays' pointers at
// +0x1C, one after the other (20, 36, 20 bytes a record) in a buffer of 2428 bytes.  Pointed at
// from the system block, at +0x204 in IRBF: looked for around there and checked, so that the
// other games (4 bytes further in Black 2, like the location) need no number of their own.
u32 events5(NDS* nds, u32 g, u16 zone)
{
    for (u32 off = 0x1F0; off <= 0x220; off += 4)
    {
        const u32 e = ram32(nds, g + off);
        if (!isRamPtr(e) || ram16(nds, e + 0x10) != zone) continue;
        const u32 nF = ram16(nds, e + 0x12), nA = ram16(nds, e + 0x14), nW = ram16(nds, e + 0x16);
        const u32 pF = ram32(nds, e + 0x1C), pA = ram32(nds, e + 0x20), pW = ram32(nds, e + 0x24), pT = ram32(nds, e + 0x28);
        if (isRamPtr(pF) && nW <= 64 && pA == pF + nF * 20 && pW == pA + nA * 36 && pT == pW + nW * 20) return e;
    }
    return 0;
}

// Generation 5: where the attributes of the square (x, z) (8 bytes: the second word is the
// collision, 0x00810001 a wall) are, in the loaded map block that holds it, 0 if none does.  The
// blocks (FieldChunk, swan field_map_chunk.h) keep their centre (VecFx32 at +4) and, 0xD0 bytes
// further, the map file (sections' offsets after "WB", "GC", "RD" or "NG" and their count, the
// terrain second: 32 by 32 squares after a 0x20, 0x20 header).  Measured in IRBF, inside and out.
u32 terrain5(NDS* nds, int x, int z)
{
    for (u32 a = 0x02000100; a < 0x02400000; a += 4)
    {
        const u32 file = ram32(nds, a);
        if (!isRamPtr(file)) continue;
        const u16 magic = ram16(nds, file);
        if (magic != 0x4257 && magic != 0x4347 && magic != 0x4452 && magic != 0x474E) continue;   // WB GC RD NG
        const u16 n = ram16(nds, file + 2);
        if (n < 2 || n > 6 || ram32(nds, file + 4) != 4 + 4u * (n + 1)) continue;
        const u32 sec = ram32(nds, file + 8), next = ram32(nds, file + 12);
        if (next < sec + 0x2004 || next > 0x80000 || ram32(nds, file + sec) != 0x00200020) continue;
        const s32 cx = (s32)ram32(nds, a - 0xD0), cz = (s32)ram32(nds, a - 0xC8);
        if (((cx >> 12) - 256) % 512 != 0 || ((cz >> 12) - 256) % 512 != 0) continue;
        const int ox = ((cx >> 12) - 256) / 16, oz = ((cz >> 12) - 256) / 16;
        if (x < ox || x >= ox + 32 || z < oz || z >= oz + 32) continue;
        return file + sec + 4 + 8u * (u32)((z - oz) * 32 + (x - ox));
    }
    return 0;
}

void readLocal(NDS* nds)
{
    Local& L = gC.local;
    bool fieldMap = false;
    if (gL->gen4)
    {
        const u32 fs = gC.sysPtr, av = ram32(nds, fs + gL->fs->avatar), obj = ram32(nds, av + gL->fs->avatarObject);
        L.valid = true;
        L.zone = (u16)ram32(nds, ram32(nds, fs + gL->fs->location));
        L.x = (s32)ram32(nds, obj + kObjPos);
        L.y = (s32)ram32(nds, obj + kObjPos + 4);
        L.z = (s32)ram32(nds, obj + kObjPos + 8);
        L.dir = (u8)(ram32(nds, obj + kObjFacing) & 3);   // 0 up, 1 down, 2 left, 3 right, as here
        L.gender = ram32(nds, av + gL->fs->avatarGender) == 1 ? 1 : 0;
        fieldMap = ram32(nds, fs + gL->fs->running) != 0;
        // The warp of this map nearest to the hero: where another player joining us arrives.
        gC.nearWarp = 0xFFFF;
        const u32 events = ram32(nds, fs + gL->fs->mapEvents);
        if (fieldMap && isRamPtr(events))
        {
            const u32 n = ram32(nds, events + 8), warps = ram32(nds, events + 0x18);
            const int tx = L.x >> 16, tz = L.z >> 16;
            int best = 1 << 30;
            for (u32 i = 0; n <= 64 && isRamPtr(warps) && i < n; i++)
            {
                const int dx = (int)ram16(nds, warps + i * 12) - tx, dz = (int)ram16(nds, warps + i * 12 + 2) - tz;
                if (dx * dx + dz * dz < best) { best = dx * dx + dz * dz; gC.nearWarp = (u16)i; }
            }
            noteVisited(L.zone);
        }
    }
    else
    {
    u32 g = ram32(nds, gC.sysPtr);
    u32 loc = g + gL->sysLocation;
    u16 zone = ram16(nds, loc);
    if (!gC.assets.zoneMatrix.empty() && zone >= gC.assets.zoneMatrix.size())
    {
        L.valid = false;
        return;
    }
    L.valid = true;
    L.zone = zone;
    L.x = (s32)ram32(nds, loc + 4);
    L.y = (s32)ram32(nds, loc + 8);
    L.z = (s32)ram32(nds, loc + 12);
    L.dir = angleToDir(ram16(nds, loc + 0x18));
    u8 gender = ram8(nds, g + gL->sysGender);
    L.gender = (gender == 1) ? 1 : 0;
    fieldMap = ram32(nds, g + kSysFieldMap) != 0;
    // The warp of this zone nearest to the hero (its position in units, like the hero's).
    gC.nearWarp = 0xFFFF;
    const u32 events = fieldMap ? events5(nds, g, zone) : 0;
    if (events)
    {
        const u32 n = ram16(nds, events + 0x16), warps = ram32(nds, events + 0x24);
        const int ux = L.x >> 12, uz = L.z >> 12;
        int best = 1 << 30;
        for (u32 i = 0; i < n; i++)
        {
            const int dx = (int)ram16(nds, warps + i * 20 + 8) - ux, dz = (int)ram16(nds, warps + i * 20 + 12) - uz;
            if (dx * dx + dz * dz < best) { best = dx * dx + dz * dz; gC.nearWarp = (u16)i; }
        }
        noteVisited(zone);
    }
    }
    bool engineAOnTop = (nds->PowerControl9 & 0x8000) != 0;
    bool bg0Is3D = (nds->GPU.GPU2D_A.DispCnt & 0x108) == 0x108;
    L.field = fieldMap && engineAOnTop && bg0Is3D;

    // Movement class from the per-frame displacement (emulated frames, so
    // fast-forward does not turn a walk into a run).
    float d = 0;
    if (L.havePrev) d = (fabsf((float)(L.x - L.px)) + fabsf((float)(L.z - L.pz))) / 4096.f;
    if (d > 8.f) d = 0;             // warp, not movement
    L.px = L.x; L.pz = L.z; L.havePrev = true;
    L.speedHist[L.speedPos] = d;
    L.speedPos = (L.speedPos + 1) & 3;
    float avg = (L.speedHist[0] + L.speedHist[1] + L.speedHist[2] + L.speedHist[3]) / 4.f;
    L.motion = (avg < 0.2f) ? 0 : (avg <= 1.5f) ? 1 : (avg <= 2.6f) ? 2 : 3;
    if (L.motion == 3) L.onBike = true;
    else if (L.motion != 0) L.onBike = false;
}

// World (units) to top-screen pixels; w = clip-space depth.
bool project(const Cam& c, float x, float y, float z, float& sx, float& sy, float& w)
{
    const float* m = c.cam;
    float vx = x * m[0] + y * m[3] + z * m[6] + m[9];
    float vy = x * m[1] + y * m[4] + z * m[7] + m[10];
    float vz = x * m[2] + y * m[5] + z * m[8] + m[11];
    const float* p = c.proj;
    float cx = vx * p[0] + vy * p[4] + vz * p[8] + p[12];
    float cy = vx * p[1] + vy * p[5] + vz * p[9] + p[13];
    float cw = vx * p[3] + vy * p[7] + vz * p[11] + p[15];
    if (cw < 1.f) return false;
    sx = (cx / cw + 1.f) * 128.f;
    sy = (1.f - cy / cw) * 96.f;
    w = cw;
    return true;
}

// NNS_G3dGlb is shared by every 3D pass, so at the end of a frame it can hold
// another pass's camera (every 16 frames in the overworld: one at the origin,
// 128 units back).  A field camera either shows our player on screen from a
// real distance (overworld ~237 units; the stray camera can land within 40 of
// an indoor player, whose coordinates are small) or continues the previous
// good camera.
bool camPlausible(const Cam& c)
{
    const Local& L = gC.local;
    float sx, sy, w;
    if (L.valid && project(c, L.x / 4096.f, L.y / 4096.f, L.z / 4096.f, sx, sy, w)
        && sx > -16 && sx < 272 && sy > -16 && sy < 208 && w > 64 && w < 4096)
        return true;
    const Cam& g = gC.camGood;
    if (!g.valid) return false;
    float dt = fabsf(c.cam[9] - g.cam[9]) + fabsf(c.cam[10] - g.cam[10]) + fabsf(c.cam[11] - g.cam[11]);
    float dr = 0;
    for (int i = 0; i < 9; i++) dr += fabsf(c.cam[i] - g.cam[i]);
    return dt < 48.f && dr < 0.3f;
}

void readCamera(NDS* nds)
{
    gC.camPrev = gC.camCur;
    Cam cand;
    cand.valid = glbOk(nds, gC.glb);
    if (cand.valid)
    {
        for (int i = 0; i < 16; i++) cand.proj[i] = (s32)ram32(nds, gC.glb + kGlbProj + i * 4) / 4096.f;
        for (int i = 0; i < 12; i++) cand.cam[i] = (s32)ram32(nds, gC.glb + kGlbCam + i * 4) / 4096.f;
        if (camPlausible(cand) || ++gC.badCams > 30)
        {
            gC.camGood = cand;
            gC.badCams = 0;
        }
    }
    gC.camCur = gC.camGood;
}

bool linkRoom(u16 zone)
{
    if (gL->gen4)
    {
        for (u16 room : gL->fs->linkRooms)
            if (room && room == zone) return true;
        return false;
    }
    const std::vector<u8>& zt = gC.assets.zoneType;
    return zone < zt.size() && zt[zone] == kLinkRoomZoneType;
}

bool sameWorld(u16 a, u16 b)
{
    if (a == b) return true;
    const std::vector<u16>& zm = gC.assets.zoneMatrix;
    return a < zm.size() && b < zm.size() && zm[a] == 0 && zm[b] == 0;
}

// ---------------------------------------------------------------------------
// The local player's look
// ---------------------------------------------------------------------------


int shownSex()
{
    return gC.wantSex >= 0 && gC.assets.canSwap ? gC.wantSex : gC.local.gender;
}

void heroPalette(int sex, int colour, u16* out)
{
    for (int i = 0; i < 16; i++)
    {
        u16 c = gC.assets.raw[sex][0].palette[i];
        out[i] = ((gL->outfit[sex] >> i) & 1) ? CoopLook::recolor(c, colour) : c;
    }
}

void markDirty(GPU& gpu, int bank, u32 off, u32 len)
{
    for (u32 a = off / VRAMDirtyGranularity; a <= (off + len - 1) / VRAMDirtyGranularity; a++) gpu.VRAMDirty[bank][a] = true;
}

// Shows the look on the player's own screen without touching the game's state: the trainer's
// sex stays what the save says (changing it would make the player's Pokémon traded ones: the
// game compares their trainer's sex), and the hero's pictures are swapped where the game put
// them, in the 3D texture memory (banks A to D) and its palettes (banks E to G).  The game puts
// them back at each map and each change of pose set (the bicycle...): they are looked for every
// frame.  What was changed is remembered, to be given back when the look returns to the game's.
void applyLook(NDS* nds)
{
    Assets& a = gC.assets;
    if (!a.canSwap || !gC.local.valid) return;
    GPU& gpu = nds->GPU;
    const int trueSex = gC.local.gender, sex = shownSex();
    int colour = gC.wantColour;
    if (colour < 0 || colour >= CoopLook::kPresetCount) colour = 0;

    u8* const tex[4] = { gpu.VRAM_A, gpu.VRAM_B, gpu.VRAM_C, gpu.VRAM_D };
    const u32 texSize = 0x20000;
    // The game uploads with the bank unmapped (LCDC mode), then maps it back: a bank is looked at
    // whatever its mode, and what was changed is checked by its content alone.
    auto texBank = [&](int b) { return (gpu.VRAMCNT[b] & 0x80) != 0; };

    // What was changed: still there?  Then as the look is now.
    for (size_t i = 0; i < gLook.tex.size();)
    {
        TexSite& s = gLook.tex[i];
        const std::vector<u8>& have = a.raw[s.sex][s.k].texels;
        bool keep = !memcmp(tex[s.bank] + s.off, have.data(), have.size());
        if (keep && s.sex != sex)
        {
            const std::vector<u8>& want = a.raw[sex][s.k].texels;
            memcpy(tex[s.bank] + s.off, want.data(), want.size());
            markDirty(gpu, s.bank, s.off, (u32)want.size());
            s.sex = sex;
        }
        if (!keep || s.sex == s.orig) gLook.tex.erase(gLook.tex.begin() + i);
        else i++;
    }
    // The hero's own sets, wherever the game has just put them.
    if (sex != trueSex)
        for (int b = 0; b < 4; b++)
        {
            if (!texBank(b)) continue;
            for (u32 off = 0; off + 512 <= texSize; off += 8)
            {
                u64 v;
                memcpy(&v, tex[b] + off + a.probe, 8);
                for (int k = 0; k < gL->states; k++)
                {
                    const std::vector<u8>& own = a.raw[trueSex][k].texels;
                    if (own.empty() || v != a.probeValue[trueSex][k] || off + own.size() > texSize) continue;
                    if (memcmp(tex[b] + off, own.data(), own.size())) continue;
                    memcpy(tex[b] + off, a.raw[sex][k].texels.data(), own.size());
                    markDirty(gpu, b, off, (u32)own.size());
                    gLook.tex.push_back({ b, off, k, sex, trueSex });
                    break;
                }
            }
        }

    // The palette: the shown hero's, its clothes in the outfit colour.
    u8* const pal[3] = { gpu.VRAM_E, gpu.VRAM_F, gpu.VRAM_G };
    const u32 palSize[3] = { 0x10000, 0x4000, 0x4000 };
    auto palBank = [&](int b) { return (gpu.VRAMCNT[4 + b] & 0x80) != 0; };
    u16 own[16], want[16];
    heroPalette(trueSex, 0, own);
    heroPalette(sex, colour, want);
    for (size_t i = 0; i < gLook.pal.size();)
    {
        PalSite& s = gLook.pal[i];
        bool keep = !memcmp(pal[s.bank] + s.off, s.written, 32);
        if (keep && memcmp(s.written, want, 32))
        {
            memcpy(pal[s.bank] + s.off, want, 32);
            markDirty(gpu, 4 + s.bank, s.off, 32);
            memcpy(s.written, want, 32);
        }
        if (!keep || !memcmp(s.written, own, 32)) gLook.pal.erase(gLook.pal.begin() + i);
        else i++;
    }
    if (memcmp(own, want, 32))
        for (int b = 0; b < 3; b++)
        {
            if (!palBank(b)) continue;
            for (u32 off = 0; off + 32 <= palSize[b]; off += 8)
            {
                if (memcmp(pal[b] + off, own, 32)) continue;
                memcpy(pal[b] + off, want, 32);
                markDirty(gpu, 4 + b, off, 32);
                PalSite s;
                s.bank = b; s.off = off;
                memcpy(s.written, want, 32);
                gLook.pal.push_back(s);
            }
        }
}

// The look panel's game (CoopLook.h).  Called with gLook.mx held.
// REJOINDRE, generation 4: the game's own warp panel.  The first warp event of this map is
// pointed at the other player's map and the warp nearest to them (they send it), put on a free
// square next to the hero, which is made a warp panel (TILE_BEHAVIOR_WARP_PANEL 0x67, the same in
// pokeplatinum and pokeheartgold); the hero is walked onto it and the game changes map as with
// any warp panel.  Both go back as they were if the map has not changed.  Checked in the lab on
// CPUE and IPKF (both to another map, arriving on its warp).
// Generation 5 (startTrip5): no warp panel, but a door is a wall with a warp on it, crossed by
// walking into it the warp's way (doors of houses outside are plain walls): the same with the
// square in front of the hero.
bool startTrip5(const Remote& r, int dir, std::string& why);

bool startTrip(int role, std::string& why)
{
    NDS* nds = gC.nds;
    const Local& L = gC.local;
    const Remote& r = gC.remotes[role];
    const std::string name = CoopTrade::caps(r.name[0] ? r.name : "JOUEUR", 10);
    if (!nds || !L.valid || !L.field || !sysOk(nds) || gC.trip.frames > 0 || gC.trip.wait > 0
        || (gL->gen4 && (ram32(nds, gC.sysPtr + kFsTaskman) != 0 || (gL->fs->textbox && ((ram8(nds, gC.sysPtr + gL->fs->textbox) >> 6) & 1)))))
    {
        why = "PAS ICI : RETOURNE SUR LA CARTE";
        return false;
    }
    if (!r.active || r.nearWarp == 0xFFFF) { why = "PAS D'ENTR" "\x02" "E PR" "\x02" "S DE " + name; return false; }
    const int px = L.x >> 16, pz = L.z >> 16;
    if (r.zone == L.zone && fabsf(r.x - L.x / 4096.f) < 64.f && fabsf(r.z - L.z / 4096.f) < 64.f)
    {
        why = "TU ES D" "\x02" "J" "\x02" " PR" "\x02" "S DE " + name;
        return false;
    }
    if (linkRoom(L.zone) || linkRoom(r.zone)) { why = "PAS DANS LES SALLES DE LIAISON"; return false; }
    loadVisited();
    if (!std::binary_search(gC.visited.begin(), gC.visited.end(), r.zone))
    {
        why = "TU N'ES PAS ENCORE ALL" "\x02" " L" "\x01";
        return false;
    }
    if (!gL->gen4) return startTrip5(r, L.dir, why);
    const u32 fs = gC.sysPtr, events = ram32(nds, fs + gL->fs->mapEvents), ldm = ram32(nds, fs + gL->fs->landData);
    const u32 count = isRamPtr(events) ? ram32(nds, events + 8) : 0, warps = isRamPtr(events) ? ram32(nds, events + 0x18) : 0;
    const u8 quadrant = isRamPtr(ldm) ? ram8(nds, ldm + 0xAC) : 0xFF;
    const u32 terrain = quadrant < 4 ? ram32(nds, ldm + 0x90 + quadrant * 4) : 0;
    if (!count || count > 64 || !isRamPtr(warps) || !isRamPtr(terrain)) { why = "PAS DEPUIS CETTE CARTE"; return false; }
    const auto attrAt = [&](int x, int z) { return terrain + 2 * (u32)((z & 31) * 32 + (x & 31)); };
    const auto walkable = [&](int x, int z) {
        const u16 a = ram16(nds, attrAt(x, z));
        return a != 0xFFFF && !(a & 0x8000) && (a & 0xFF) == 0;
    };
    if (ram16(nds, attrAt(px, pz)) == 0xFFFF || (ram16(nds, attrAt(px, pz)) & 0x8000)) { why = "PAS DEPUIS CETTE CARTE"; return false; }
    static const int kDx[4] = { 0, 0, -1, 1 }, kDz[4] = { -1, 1, 0, 0 };     // up, down, left, right
    int dir = -1;
    for (int k = 0; k < 5 && dir < 0; k++)
    {
        const int d = k == 0 ? L.dir : k - 1;
        const int nx = px + kDx[d], nz = pz + kDz[d];
        if (nx < 0 || nz < 0 || (nx >> 5) != (px >> 5) || (nz >> 5) != (pz >> 5) || !walkable(nx, nz)) continue;
        bool taken = false;
        for (u32 i = 0; i < count && !taken; i++)
            taken = ram16(nds, warps + i * 12) == nx && ram16(nds, warps + i * 12 + 2) == nz;
        if (!taken) dir = d;
    }
    if (dir < 0) { why = "BOUGE D'UNE CASE ET R" "\x02" "ESSAIE"; return false; }
    const int nx = px + kDx[dir], nz = pz + kDz[dir];
    auto& t = gC.trip;
    t.warpAt = warps;
    t.tileAt = attrAt(nx, nz);
    t.eventsAt = 0;
    memcpy(t.warpWas, &nds->MainRAM[t.warpAt & nds->MainRAMMask], 8);
    t.tileWas = ram16(nds, t.tileAt);
    u8* w = &nds->MainRAM[t.warpAt & nds->MainRAMMask];
    wr16(w, (u16)nx);
    wr16(w + 2, (u16)nz);
    wr16(w + 4, r.zone);
    wr16(w + 6, r.nearWarp);
    *(u16*)&nds->MainRAM[t.tileAt & nds->MainRAMMask & ~1u] = (u16)((t.tileWas & 0x7F00) | 0x67);
    t.dir = (u8)dir;
    t.zone = L.zone;
    t.x = L.x;
    t.z = L.z;
    t.frames = 24;
    t.wait = 240;
    return true;
}

bool startTrip5(const Remote& r, int dir, std::string& why)
{
    NDS* nds = gC.nds;
    const Local& L = gC.local;
    const u32 g = ram32(nds, gC.sysPtr), events = events5(nds, g, L.zone);
    if (!events) { why = "PAS DEPUIS CETTE CARTE"; return false; }
    static const int kDx[4] = { 0, 0, -1, 1 }, kDz[4] = { -1, 1, 0, 0 };     // up, down, left, right
    static const u8 kWarpWay[4] = { 2, 1, 4, 3 };                             // the warps' own numbers
    const int px = L.x >> 16, pz = L.z >> 16;
    const u32 nW = ram16(nds, events + 0x16), warps = ram32(nds, events + 0x24);
    // The square in front of the hero first (no turning), one that no warp is on.
    int way = -1;
    u32 tile = 0;
    for (int k = 0; k < 5 && way < 0; k++)
    {
        const int d = k == 0 ? (dir & 3) : k - 1;
        const int nx = px + kDx[d], nz = pz + kDz[d];
        if (nx < 0 || nz < 0) continue;
        bool taken = false;
        for (u32 i = 0; i < nW && !taken; i++)
            taken = ram16(nds, warps + i * 20 + 8) >> 4 == (u32)nx && ram16(nds, warps + i * 20 + 12) >> 4 == (u32)nz;
        if (taken || !(tile = terrain5(nds, nx, nz))) continue;
        way = d;
    }
    if (way < 0) { why = "BOUGE D'UNE CASE ET R" "\x02" "ESSAIE"; return false; }
    const int nx = px + kDx[way], nz = pz + kDz[way];
    auto& t = gC.trip;
    t.eventsAt = events;
    t.countWas = (u16)nW;
    t.warpsWas = warps;
    // A warp of our own after the zone's records when the end of the buffer is free (a zone with
    // no warp at all, most routes), otherwise the first warp written over.
    const u32 spare = ram32(nds, events + 0x1C) + 2428 - 20;
    bool free = true;
    for (u32 i = 0; i < 20; i += 4) free = free && ram32(nds, spare + i) == 0;
    if (!free && !nW) { why = "PAS DEPUIS CETTE CARTE"; return false; }
    t.warpAt = free ? spare : warps;
    memcpy(t.warpWas, &nds->MainRAM[t.warpAt & nds->MainRAMMask], 20);
    t.tileAt = tile + 4;
    t.tileWas = ram32(nds, t.tileAt);
    u8* w = &nds->MainRAM[t.warpAt & nds->MainRAMMask];
    memset(w, 0, 20);
    wr16(w, r.zone);
    wr16(w + 2, r.nearWarp);
    w[4] = kWarpWay[way];
    w[5] = 2;                                   // the stairs' fade, like the bedroom's
    wr16(w + 8, (u16)(nx * 16 + 8));
    wr16(w + 10, (u16)(s16)(L.y >> 12));
    wr16(w + 12, (u16)(nz * 16 + 8));
    wr16(w + 14, 1);
    wr16(w + 16, 1);
    if (free)
    {
        wr16(&nds->MainRAM[(events + 0x16) & nds->MainRAMMask], 1);
        *(u32*)&nds->MainRAM[(events + 0x24) & nds->MainRAMMask & ~3u] = spare;
    }
    *(u32*)&nds->MainRAM[t.tileAt & nds->MainRAMMask & ~3u] = 0x00810001;     // a wall
    t.dir = (u8)way;
    t.zone = L.zone;
    t.x = L.x;
    t.z = L.z;
    t.frames = way == (dir & 3) ? 24 : 36;     // turning first takes a few frames more
    t.wait = 240;
    return true;
}

// Each frame: the hero held towards the warp panel, then everything put back if the map did not
// change (an NPC in the way, a script that started).  The keys the game gets instead of the real
// ones while walking.
u32 tripKeys(u32 mask)
{
    auto& t = gC.trip;
    if (t.frames <= 0 && t.wait <= 0) return mask;
    NDS* nds = gC.nds;
    if (gC.local.zone != t.zone || abs((gC.local.x - t.x) >> 16) + abs((gC.local.z - t.z) >> 16) > 3)
    {
        t.frames = t.wait = 0;            // arrived: the old map's data is gone with it
        return mask;
    }
    if (t.frames > 0)
    {
        t.frames--;
        static const int kBit[4] = { 6, 7, 5, 4 };   // up, down, left, right
        return (mask | 0x3FF) & ~(1u << kBit[t.dir & 3]);
    }
    if (--t.wait == 0 && nds)
    {
        if (t.eventsAt)
        {
            memcpy(&nds->MainRAM[t.warpAt & nds->MainRAMMask], t.warpWas, 20);
            *(u32*)&nds->MainRAM[t.tileAt & nds->MainRAMMask & ~3u] = t.tileWas;
            wr16(&nds->MainRAM[(t.eventsAt + 0x16) & nds->MainRAMMask], t.countWas);
            *(u32*)&nds->MainRAM[(t.eventsAt + 0x24) & nds->MainRAMMask & ~3u] = t.warpsWas;
        }
        else
        {
            memcpy(&nds->MainRAM[t.warpAt & nds->MainRAMMask], t.warpWas, 8);
            *(u16*)&nds->MainRAM[t.tileAt & nds->MainRAMMask & ~1u] = (u16)t.tileWas;
        }
    }
    return mask;
}

struct DsLook : CoopLook::Game
{
    std::vector<int> roles;
    bool hasLook() const override { return gC.assets.canSwap; }
    int travelers() override
    {
        roles.clear();
        if (!gC.local.valid) return 0;
        for (int role = 1; role <= 8; role++)
            if (gC.remotes[role].active && gC.remotes[role].havePos && gC.remotes[role].nearWarp != 0xFFFF) roles.push_back(role);
        return (int)roles.size();
    }
    std::string travelerName(int i) override
    {
        if (i < 0 || i >= (int)roles.size()) return std::string();
        const Remote& r = gC.remotes[roles[i]];
        return CoopTrade::caps(r.name[0] ? r.name : "JOUEUR", 10);
    }
    bool travel(int i, std::string& why) override
    {
        if (i < 0 || i >= (int)roles.size()) { why = "PLUS PERSONNE ICI"; return false; }
        return startTrip(roles[i], why);
    }
    int sex() override
    {
        if (!gC.local.valid) return -1;
        const int look = gLook.panel.lookSex();
        return look >= 0 && gC.assets.canSwap ? look : gC.local.gender;
    }
    bool setSex(int sex, std::string& why) override
    {
        if (!gC.assets.canSwap) { why = "PAS DANS CE JEU"; return false; }
        gLook.panel.setLookSex(sex == gC.local.gender ? -1 : sex);
        return true;
    }
    bool hasColours() const override { return gC.assets.canSwap; }
};

// ---------------------------------------------------------------------------
// Remote players
// ---------------------------------------------------------------------------

// The role of the player one square ahead of ours, the way our hero looks (or on our own
// square: the players do not block each other); -1 when there is none.
int facedPlayer()
{
    const Local& L = gC.local;
    // In the link rooms, A in front of another player is the game's own (Union Room: battles).
    if (!L.valid || !L.field || linkRoom(L.zone)) return -1;
    static const float aheadX[4] = { 0, 0, -16, 16 }, aheadZ[4] = { -16, 16, 0, 0 };    // up, down, left, right
    const float lx = L.x / 4096.f, ly = L.y / 4096.f, lz = L.z / 4096.f;
    int same = -1;
    for (int role = 1; role <= 8; role++)
    {
        const Remote& r = gC.remotes[role];
        if (!r.active || !r.havePos || !(r.flags & 1) || !sameWorld(L.zone, r.zone) || fabsf(r.y - ly) > 24.f) continue;
        const float dx = r.x - lx, dz = r.z - lz;
        if (fabsf(dx - aheadX[L.dir & 3]) < 9.f && fabsf(dz - aheadZ[L.dir & 3]) < 9.f) return role;
        if (fabsf(dx) < 9.f && fabsf(dz) < 9.f) same = role;
    }
    return same;
}

// The menu between two players (CoopTrade.h): its session, drawn from the interface thread.
struct TradeUi
{
    std::mutex mx;
    CoopTrade::Session session;
    NDS* nds = nullptr;             // emulation thread only
    CoopNews::Tracker news;         // what this player's game tells the others
    std::string evolvedName;        // the species the last Pokémon received became (a trade evolution)
    int newsFrames = 0;
    int newsMisses = 0;             // checks in a row the game could not be read
};
TradeUi gTrade;

// ---------------------------------------------------------------------------
// COMBATTRE: a trainer battle on the spot against the other player's exact party (Diamond, Pearl,
// Platinum, HeartGold and SoulSilver, French).  The game has no way to start a battle without a script, so a small routine
// (asm in the session's lab, scratchpad ds-battle/asm) lives in dead code of the game (unused
// script commands) and the entry of the field's task runner jumps to it: when the mod posts a
// trainer number in its mailbox and no task runs, it starts the game's own trainer encounter
// (Encounter_NewVsTrainer / SetupAndStartTrainerBattle).  Then the mod finds the battle's
// parameters (FieldBattleDTO / BattleSetup: battleType, then the four parties), puts the other
// player's records in the enemy party, sets BATTLE_TYPE_DEBUG (bit 31: the game copies nothing
// of the battle back, no experience, no money, no Pokedex, no HP), and turns a loss into a win
// before the game reads it (no blackout); the real outcome is kept for the menu.  Measured in the
// lab on 2026-11-12 (pret/pokeplatinum, pret/pokeheartgold).
// ---------------------------------------------------------------------------
namespace
{

const u8 kStubPt[] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x38, 0xB5, 0x05, 0x1C, 0x0A, 0x49, 0x08, 0x68, 0x00, 0x28, 0x0D, 0xD0, 0x2A, 0x69, 0x00, 0x2A, 0x0A, 0xD1, 0x00, 0x22, 0x0A, 0x60, 0x00, 0x23, 0xCB, 0x60, 0x40, 0x1E, 0x48, 0x60, 0x28, 0x1C, 0x04, 0x49, 0x00, 0x22, 0x04, 0x4B, 0x98, 0x47, 0x28, 0x69, 0x00, 0x28, 0x03, 0x4B, 0x18, 0x47, 0xF0, 0xF7, 0x03, 0x02, 0x41, 0xF8, 0x03, 0x02, 0xA9, 0x09, 0x05, 0x02, 0x05, 0x0A, 0x05, 0x02, 0x38, 0xB5, 0x82, 0xB0, 0x04, 0x1C, 0xA1, 0x68, 0x00, 0x29, 0x0F, 0xD1, 0x01, 0x21, 0xA1, 0x60, 0x09, 0x48, 0x41, 0x68, 0x08, 0x30, 0x01, 0x90, 0x0B, 0x20, 0x00, 0x90, 0x20, 0x1C, 0x00, 0x22, 0x00, 0x23, 0x06, 0x4D, 0xA8, 0x47, 0x02, 0xB0, 0x00, 0x20, 0x38, 0xBD, 0x02, 0x48, 0x01, 0x21, 0xC1, 0x60, 0x02, 0xB0, 0x01, 0x20, 0x38, 0xBD, 0xF0, 0xF7, 0x03, 0x02, 0x71, 0x16, 0x05, 0x02 };
const u8 kStubHg[] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x38, 0xB5, 0x05, 0x1C, 0x0A, 0x49, 0x08, 0x68, 0x00, 0x28, 0x0D, 0xD0, 0x2A, 0x69, 0x00, 0x2A, 0x0A, 0xD1, 0x00, 0x22, 0x0A, 0x60, 0x00, 0x23, 0xCB, 0x60, 0x40, 0x1E, 0x48, 0x60, 0x28, 0x1C, 0x04, 0x49, 0x00, 0x22, 0x04, 0x4B, 0x98, 0x47, 0x28, 0x69, 0x00, 0x28, 0x03, 0x4B, 0x18, 0x47, 0x18, 0x09, 0x04, 0x02, 0x69, 0x09, 0x04, 0x02, 0xF1, 0x04, 0x05, 0x02, 0x4D, 0x05, 0x05, 0x02, 0x38, 0xB5, 0x84, 0xB0, 0x04, 0x1C, 0xA1, 0x68, 0x00, 0x29, 0x12, 0xD1, 0x01, 0x21, 0xA1, 0x60, 0x0B, 0x48, 0x41, 0x68, 0x08, 0x30, 0x03, 0x90, 0x0B, 0x20, 0x02, 0x90, 0x00, 0x20, 0x00, 0x90, 0x01, 0x90, 0x20, 0x1C, 0x00, 0x22, 0x00, 0x23, 0x06, 0x4D, 0xA8, 0x47, 0x04, 0xB0, 0x00, 0x20, 0x38, 0xBD, 0x03, 0x48, 0x01, 0x21, 0xC1, 0x60, 0x04, 0xB0, 0x01, 0x20, 0x38, 0xBD, 0x00, 0x00, 0x18, 0x09, 0x04, 0x02, 0x71, 0x13, 0x05, 0x02 };
const u8 kStubDp[] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x38, 0xB5, 0x05, 0x1C, 0x0A, 0x49, 0x08, 0x68, 0x00, 0x28, 0x0D, 0xD0, 0x2A, 0x69, 0x00, 0x2A, 0x0A, 0xD1, 0x00, 0x22, 0x0A, 0x60, 0x00, 0x23, 0xCB, 0x60, 0x40, 0x1E, 0x48, 0x60, 0x28, 0x1C, 0x04, 0x49, 0x00, 0x22, 0x04, 0x4B, 0x98, 0x47, 0x28, 0x69, 0x00, 0x28, 0x03, 0x4B, 0x18, 0x47, 0x70, 0x9A, 0x03, 0x02, 0xC1, 0x9A, 0x03, 0x02, 0x3D, 0x64, 0x04, 0x02, 0x99, 0x64, 0x04, 0x02, 0x38, 0xB5, 0x82, 0xB0, 0x04, 0x1C, 0xA1, 0x68, 0x00, 0x29, 0x0F, 0xD1, 0x01, 0x21, 0xA1, 0x60, 0x09, 0x48, 0x41, 0x68, 0x08, 0x30, 0x01, 0x90, 0x0B, 0x20, 0x00, 0x90, 0x20, 0x1C, 0x00, 0x22, 0x00, 0x23, 0x06, 0x4D, 0xA8, 0x47, 0x02, 0xB0, 0x00, 0x20, 0x38, 0xBD, 0x02, 0x48, 0x01, 0x21, 0xC1, 0x60, 0x02, 0xB0, 0x01, 0x20, 0x38, 0xBD, 0x70, 0x9A, 0x03, 0x02, 0x59, 0x71, 0x04, 0x02 };   // Diamond and Pearl alike
// The fifth generation's (scratchpad ds-battle5): the hook is GSYS_FeedEventsFromProvider's entry, the
// routine creates EventTrainerBattleCall (no blackout) and puts it in GameSystem's event slot.
const u8 kStubN2[] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x70, 0xB5, 0x05, 0x1C, 0x0C, 0x1C, 0x16, 0x1C, 0x13, 0x49, 0x08, 0x68, 0x00, 0x28, 0x20, 0xD0, 0xAA, 0x69, 0x00, 0x2A, 0x1D, 0xD1, 0x2A, 0x6A, 0x00, 0x2A, 0x1A, 0xD0, 0x00, 0x23, 0x0B, 0x60, 0xCB, 0x60, 0x40, 0x1E, 0x48, 0x60, 0x83, 0xB0, 0x00, 0x90, 0x01, 0x93, 0x01, 0x20, 0x02, 0x90, 0x11, 0x1C, 0x28, 0x1C, 0x00, 0x22, 0x09, 0x4C, 0xA0, 0x47, 0xC1, 0x68, 0x00, 0x22, 0x4A, 0x61, 0x8A, 0x68, 0x05, 0x4B, 0x18, 0x61, 0x5A, 0x61, 0x9D, 0x61, 0xA8, 0x61, 0x03, 0xB0, 0x01, 0x20, 0x70, 0xBD, 0x28, 0x1C, 0x02, 0x4B, 0x18, 0x47, 0x00, 0x20, 0x00, 0x02, 0xDD, 0x86, 0x16, 0x02, 0xD5, 0x6D, 0x01, 0x02 };
const u8 kStubW2[] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x70, 0xB5, 0x05, 0x1C, 0x0C, 0x1C, 0x16, 0x1C, 0x13, 0x49, 0x08, 0x68, 0x00, 0x28, 0x20, 0xD0, 0xAA, 0x69, 0x00, 0x2A, 0x1D, 0xD1, 0x2A, 0x6A, 0x00, 0x2A, 0x1A, 0xD0, 0x00, 0x23, 0x0B, 0x60, 0xCB, 0x60, 0x40, 0x1E, 0x48, 0x60, 0x83, 0xB0, 0x00, 0x90, 0x01, 0x93, 0x01, 0x20, 0x02, 0x90, 0x11, 0x1C, 0x28, 0x1C, 0x00, 0x22, 0x09, 0x4C, 0xA0, 0x47, 0xC1, 0x68, 0x00, 0x22, 0x4A, 0x61, 0x8A, 0x68, 0x05, 0x4B, 0x18, 0x61, 0x5A, 0x61, 0x9D, 0x61, 0xA8, 0x61, 0x03, 0xB0, 0x01, 0x20, 0x70, 0xBD, 0x28, 0x1C, 0x02, 0x4B, 0x18, 0x47, 0x00, 0x20, 0x00, 0x02, 0xFD, 0x86, 0x16, 0x02, 0xD5, 0x6D, 0x01, 0x02 };
const u8 kStubN1[] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x70, 0xB5, 0x05, 0x1C, 0x0C, 0x1C, 0x16, 0x1C, 0x13, 0x49, 0x08, 0x68, 0x00, 0x28, 0x20, 0xD0, 0xAA, 0x69, 0x00, 0x2A, 0x1D, 0xD1, 0x2A, 0x6A, 0x00, 0x2A, 0x1A, 0xD0, 0x00, 0x23, 0x0B, 0x60, 0xCB, 0x60, 0x40, 0x1E, 0x48, 0x60, 0x83, 0xB0, 0x00, 0x90, 0x01, 0x93, 0x01, 0x20, 0x02, 0x90, 0x11, 0x1C, 0x28, 0x1C, 0x00, 0x22, 0x09, 0x4C, 0xA0, 0x47, 0xC1, 0x68, 0x00, 0x22, 0x4A, 0x61, 0x8A, 0x68, 0x05, 0x4B, 0x18, 0x61, 0x5A, 0x61, 0x9D, 0x61, 0xA8, 0x61, 0x03, 0xB0, 0x01, 0x20, 0x70, 0xBD, 0x28, 0x1C, 0x02, 0x4B, 0x18, 0x47, 0x00, 0x20, 0x00, 0x02, 0x89, 0xE7, 0x16, 0x02, 0xE1, 0x23, 0x01, 0x02 };
const u8 kStubW1[] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x70, 0xB5, 0x05, 0x1C, 0x0C, 0x1C, 0x16, 0x1C, 0x13, 0x49, 0x08, 0x68, 0x00, 0x28, 0x20, 0xD0, 0xAA, 0x69, 0x00, 0x2A, 0x1D, 0xD1, 0x2A, 0x6A, 0x00, 0x2A, 0x1A, 0xD0, 0x00, 0x23, 0x0B, 0x60, 0xCB, 0x60, 0x40, 0x1E, 0x48, 0x60, 0x83, 0xB0, 0x00, 0x90, 0x01, 0x93, 0x01, 0x20, 0x02, 0x90, 0x11, 0x1C, 0x28, 0x1C, 0x00, 0x22, 0x09, 0x4C, 0xA0, 0x47, 0xC1, 0x68, 0x00, 0x22, 0x4A, 0x61, 0x8A, 0x68, 0x05, 0x4B, 0x18, 0x61, 0x5A, 0x61, 0x9D, 0x61, 0xA8, 0x61, 0x03, 0xB0, 0x01, 0x20, 0x70, 0xBD, 0x28, 0x1C, 0x02, 0x4B, 0x18, 0x47, 0x00, 0x20, 0x00, 0x02, 0xA9, 0xE7, 0x16, 0x02, 0xE1, 0x23, 0x01, 0x02 };

struct DsBattleAt
{
    const char* code;          // the cartridge's game code
    u32 base;                  // the routine's place: its mailbox first (request, trainer, result, done)
    const u8* stub;
    size_t stubSize;
    u32 hook;                  // the task runner's entry, where `ldr r3, [pc]; bx r3` goes
    u16 trainer;               // a trainer of the game whose battle is taken over
    bool gen5 = false;         // Black and White: the mailbox is 0x20 bytes, the battle's setup comes in it
    u32 resultAt = 0;          // gen 5: the result in BtlSetup (1 won, 0 lost, 3 forfeit)
};
const DsBattleAt kDsBattle[] = {
    { "CPUF", 0x0203F7F0, kStubPt, sizeof(kStubPt), 0x020509FC, 1 },
    { "IPKF", 0x02040918, kStubHg, sizeof(kStubHg), 0x02050544, 1 },
    { "IPGF", 0x02040918, kStubHg, sizeof(kStubHg), 0x02050544, 1 },   // SoulSilver: HeartGold's addresses
    { "ADAF", 0x02039A70, kStubDp, sizeof(kStubDp), 0x02046490, 1 },
    { "APAF", 0x02039A70, kStubDp, sizeof(kStubDp), 0x02046490, 1 },
    // Black 2, White 2, Black, White: the routine in RAM that stays zero at the start of main RAM.
    { "IREF", 0x02002000, kStubN2, sizeof(kStubN2), 0x02016DCC, 1, true, 0xA8 },
    { "IRDF", 0x02002000, kStubW2, sizeof(kStubW2), 0x02016DCC, 1, true, 0xA8 },
    { "IRBF", 0x02002000, kStubN1, sizeof(kStubN1), 0x020123D8, 1, true, 0x8C },
    { "IRAF", 0x02002000, kStubW1, sizeof(kStubW1), 0x020123D8, 1, true, 0x8C },
};

// The real one against one (fourth generation): both games run the same link battle, each from its
// own side.  The game's battle video mode (BATTLE_STATUS_RECORDING) runs a whole link battle on one
// console, its server too, from the side of the player the video was made by (networkID); battle
// videos replay the same on both consoles, so two games given the same parties and seed play the
// same battle.  The mod then gives this player's battler the player's own menus and the other one
// the link's (which only wait), and puts the other player's choices where the game waits for them
// (ioBuffer), as the wireless link would.  The stop button of a video is never made.  Measured in
// the lab on 2026-11-15 (pret/pokeplatinum: battle_main.c, battle_controller_player.c, battle_display.c).
struct DsLinkAt
{
    const char* code;
    u8 engine;                 // same number: the same battle engine (Diamond and Pearl, HeartGold and SoulSilver)
    u32 dtoStatus, dtoSeed, dtoNet, dtoInfo, dtoBackground, dtoTerrain, dtoWeather;
    u32 bsCtx, bsBattlers, bsMax, bsSeed, bsStop, bsResult;
    u32 btBoot;                // in the battler: its boot state (0 this console's player, 2 the link)
    u32 ctxIo, ctxCursor, ctxScript, ctxFlags, ctxActions, ctxRecorded;
    u32 opWaitMon;             // the battle script's command that waits for replacements
    u32 ctlMoveEnd, ctlResult; // the server's commands BATTLE_CONTROL_MOVE_END and _RESULT
    u32 player[6], link[6];    // the battler's menus: the player's, the link's
    // Diamond and Pearl have no battle videos: a plain battle on both consoles instead (see
    // dsLinkSetup), the battle's calls to the game's random generator sent to one of its own.
    bool video = true;
    u8 stEnd = 14, stCmd = 1, stMove = 4, stTarget = 6, stParty = 10, stRun = 12;   // curCommandState
    u32 rngLo = 0, rngHi = 0;  // the battle code whose random calls get the battle's generator
    u32 btType = 0x195;        // in the battler: its side for the view (0 this player's, 1 the other)
};
const DsLinkAt kDsLink[] = {
    { "CPUF", 1, 0x18C, 0x19C, 0x1B0, 0xF8, 0x150, 0x154, 0x174,
      0x2C, 0x30, 0x40, 0x2448, 0x2478, 0x241C, 0x196,
      0x2300, 0xB4, 0x2700, 0x13C, 0x21A8, 0x314C, 44, 39, 41,
      { 0x022607B1, 0x02260EE9, 0x022611FD, 0x022614C5, 0x02262175, 0x022626D9 },
      { 0x02260DCD, 0x02261161, 0x022613D5, 0x02262091, 0x022625F5, 0x02262935 } },
    // HeartGold and SoulSilver (pret/pokeheartgold): the same places but the background, the stop
    // button, and one more server command (the Bug-Catching Contest's ball) before the last ones.
    { "IPKF", 3, 0x18C, 0x19C, 0x1B0, 0xF8, 0x14C, 0x150, 0x174,
      0x2C, 0x30, 0x40, 0x2448, 0x247C, 0x241C, 0x196,
      0x2300, 0xB4, 0x2700, 0x13C, 0x21A8, 0x314C, 44, 40, 42,
      { 0x0225DAF5, 0x0225E271, 0x0225E589, 0x0225E851, 0x0225F501, 0x0225FA65 },
      { 0x0225E155, 0x0225E4ED, 0x0225E761, 0x0225F41D, 0x0225F981, 0x0225FCC1 } },
    { "IPGF", 3, 0x18C, 0x19C, 0x1B0, 0xF8, 0x14C, 0x150, 0x174,
      0x2C, 0x30, 0x40, 0x2448, 0x247C, 0x241C, 0x196,
      0x2300, 0xB4, 0x2700, 0x13C, 0x21A8, 0x314C, 44, 40, 42,
      { 0x0225DAF5, 0x0225E271, 0x0225E589, 0x0225E851, 0x0225F501, 0x0225FA65 },
      { 0x0225E155, 0x0225E4ED, 0x0225E761, 0x0225F41D, 0x0225F981, 0x0225FCC1 } },
    // Diamond and Pearl (pret/pokediamond, French ROMs measured in the lab on 2026-11-16): the
    // same battle structures as Platinum, one command state less (no SELECT2), no video fields.
    { "ADAF", 2, 0, 0, 0, 0xF8, 0x150, 0x154, 0x174,
      0x2C, 0x30, 0x40, 0, 0, 0x2418, 0x196,
      0x2300, 0xB4, 0x2700, 0x13C, 0x21A8, 0, 44, 39, 41,
      { 0x02250DD9, 0x022513A5, 0x0225161D, 0x022517ED, 0x02252411, 0x022528AD },
      { 0x022512DD, 0x022515FD, 0x022517CD, 0x022523D9, 0x0225288D, 0x02252A9D },
      false, 13, 1, 3, 5, 9, 11, 0x02232000, 0x0224D400 },
    { "APAF", 2, 0, 0, 0, 0xF8, 0x150, 0x154, 0x174,
      0x2C, 0x30, 0x40, 0, 0, 0x2418, 0x196,
      0x2300, 0xB4, 0x2700, 0x13C, 0x21A8, 0, 44, 39, 41,
      { 0x02250DD9, 0x022513A5, 0x0225161D, 0x022517ED, 0x02252411, 0x022528AD },
      { 0x022512DD, 0x022515FD, 0x022517CD, 0x022523D9, 0x0225288D, 0x02252A9D },
      false, 13, 1, 3, 5, 9, 11, 0x02232000, 0x0224D400 },
};

const DsLinkAt* dsLinkAt(NDS* nds)
{
    char code[5] = {};
    for (int i = 0; i < 4; i++) code[i] = (char)ram8(nds, 0x027FFE0C + i);
    for (const DsLinkAt& l : kDsLink)
        if (!strcmp(code, l.code)) return &l;
    return nullptr;
}

// The real one against one (fifth generation, pokebw2 btl_main.c, btl_client.c, btl_adapter.c): the
// battle runs alone on each console, a server and two clients (the player's, an AI's) talking
// through adapters.  Both consoles get the same server: the same seed (every copy of the battle's
// random state replaced once the clients exist), the parties in the order of the link (the one who
// asked is client 0: playerClientId = role puts this player's party at its place) and the same
// rules (a facility battle: no experience, nothing copied back; the Set style, no Chatter volume).
// The AI's client is stopped (its main step out of range) and the mod answers its adapter: the other
// player's choices when the server asks for one, an empty answer otherwise.  This player's answers
// are read on their adapter once given (its unused command copy then marked).  For the second
// player the two clients swap who they are once the view exists (the view's client becomes client
// 1), and the view, the top screen and the battle's texts are told so.  Measured in the lab on
// 2026-11-16 (Black 2, Black).
struct Ds5LinkAt
{
    const char* code;
    u8 engine;
    u32 setupPc, setupTerrain, setupWeather;
    u32 mmView, mmClients, mmTrainers, trainerSize, mmChatter, mmRand, mmSetStyle, mmPokeCon;
    u32 clParty, clId2, clActions, clAdapter, clDummy, clId, clMainSeq;
    u32 coreId, coreScu, scuId, strId;   // strId: in the texts' work (found by mainModule, pokeCon)
};
const Ds5LinkAt kDs5Link[] = {
    { "IREF", 5, 0x21, 0x0C, 0x10, 0x4, 0x10, 0x20, 0x28, 0x3E0, 0x3F0, 0x46F, 0xC8,
      0x120, 0x129, 0x12C, 0x50, 0xE8, 0x1AE, 0x1B0, 0xC, 0x1C0, 0x140, 0x64 },
    { "IRDF", 5, 0x21, 0x0C, 0x10, 0x4, 0x10, 0x20, 0x28, 0x3E0, 0x3F0, 0x46F, 0xC8,
      0x120, 0x129, 0x12C, 0x50, 0xE8, 0x1AE, 0x1B0, 0xC, 0x1C0, 0x140, 0x64 },
    // Black and White: a smaller client and texts' work (8 message files), the top screen elsewhere.
    { "IRBF", 4, 0x21, 0x0C, 0x10, 0x4, 0x10, 0x20, 0x28, 0x3E0, 0x3F0, 0x46F, 0xC8,
      0x118, 0x121, 0x124, 0x50, 0xE0, 0x1A6, 0x1A8, 0xC, 0x17C, 0x140, 0x54 },
    { "IRAF", 4, 0x21, 0x0C, 0x10, 0x4, 0x10, 0x20, 0x28, 0x3E0, 0x3F0, 0x46F, 0xC8,
      0x118, 0x121, 0x124, 0x50, 0xE0, 0x1A6, 0x1A8, 0xC, 0x17C, 0x140, 0x54 },
};

const Ds5LinkAt* ds5LinkAt(NDS* nds)
{
    char code[5] = {};
    for (int i = 0; i < 4; i++) code[i] = (char)ram8(nds, 0x027FFE0C + i);
    for (const Ds5LinkAt& l : kDs5Link)
        if (!strcmp(code, l.code)) return &l;
    return nullptr;
}

// The battle engine this game links with (0: no real one against one here).
int linkEngine(NDS* nds)
{
    if (const DsLinkAt* l = dsLinkAt(nds)) return l->engine;
    if (const Ds5LinkAt* l = ds5LinkAt(nds)) return l->engine;
    return 0;
}

struct DsBattleState
{
    enum Phase { Off, Requested, Fighting };
    Phase phase = Off;
    const DsBattleAt* at = nullptr;
    bool searched = false;
    int frames = 0;
    u32 dto = 0;
    u32 lastCount = 0;         // the enemy party's size the game has built so far
    u32 gsys = 0;              // gen 5: GameSystem (its event at +0x18, the field at +0x20)
    bool started = false;      // gen 5: the field closed for the battle
    int last = -1;             // gen 5: the result last read while the setup lived
    int stable = 0;            // frames it has kept that size
    int outcome = -1;          // 1 won, 2 lost
    int reported = -1;         // what battleOutcome gives once, after the battle
    std::vector<std::vector<u8>> theirs;
    std::string name;

    // The link (DsLinkAt): set up from the session's first words, kept for one battle.
    int role = -1;             // 0 the one who asked, 1 the other
    bool helloSent = false;
    int peerEngine = -1;       // what the other's game said (0: no link there)
    bool seedKnown = false;
    u32 seed = 0;
    const DsLinkAt* lk = nullptr;   // this battle is linked
    u32 bs = 0;                // the BattleSystem
    bool patched = false;
    u8 asked = 0;              // no video: what this player was asked this turn (command, move, target, party)
    bool turnSent = false, switchArmed = false;
    bool gone = false, goneDone = false;
    bool quitMe = false;       // no video: this player gave up (FUITE)
    std::deque<u32> in;        // the other's choices, in order
    std::deque<std::vector<u8>> out;
    // Fifth generation (Ds5LinkAt).
    const Ds5LinkAt* lk5 = nullptr;
    u32 mm = 0;                // the battle's main module
    int stage5 = 0;            // 1 seed and rules in, 2 the clients know who they are
    u32 local5 = 0, remote5 = 0;   // the client with the view, the stopped one
    std::deque<std::vector<u32>> in5;   // the other's answers, in order
    int ask5 = 0;              // the question this player has not answered yet (for the lab)
    int quit5 = 0;             // a forfeit (a facility battle's escape): 1 this player's, 2 the other's
};
DsBattleState gBattle;

void dsLinkReset()
{
    DsBattleState& b = gBattle;
    b.role = -1;
    b.helloSent = false;
    b.peerEngine = -1;
    b.seedKnown = false;
    b.seed = 0;
    b.lk = nullptr;
    b.bs = 0;
    b.patched = false;
    b.asked = 0;
    b.turnSent = b.switchArmed = false;
    b.gone = b.goneDone = false;
    b.quitMe = false;
    b.in.clear();
    b.out.clear();
    b.lk5 = nullptr;
    b.mm = 0;
    b.stage5 = 0;
    b.local5 = b.remote5 = 0;
    b.in5.clear();
    b.ask5 = 0;
    b.quit5 = 0;
}

u32 ramW(NDS* nds, u32 a, u32 v) { *(u32*)&nds->MainRAM[a & nds->MainRAMMask & ~3u] = v; return v; }

const DsBattleAt* dsBattleAt(NDS* nds)
{
    if (!gBattle.searched)
    {
        gBattle.searched = true;
        char code[5] = {};
        for (int i = 0; i < 4; i++) code[i] = (char)ram8(nds, 0x027FFE0C + i);
        for (const DsBattleAt& b : kDsBattle)
            if (!strcmp(code, b.code)) gBattle.at = &b;
    }
    return gBattle.at;
}

// The routine in place, and the hook at the task runner's entry (once; the game keeps them).
void dsBattleInstall(NDS* nds, const DsBattleAt& b)
{
    const u8 patch[8] = { 0x00, 0x4B, 0x18, 0x47, 0, 0, 0, 0 };
    u8 want[8];
    memcpy(want, patch, 8);
    const u32 entry = b.gen5 ? 0x20 : 16;      // after the mailbox
    const u32 target = b.base + entry + 1;
    memcpy(want + 4, &target, 4);
    if (!memcmp(&nds->MainRAM[b.hook & nds->MainRAMMask], want, 8) &&
        !memcmp(&nds->MainRAM[(b.base + entry) & nds->MainRAMMask], b.stub + entry, b.stubSize - entry))
        return;
    memcpy(&nds->MainRAM[b.base & nds->MainRAMMask], b.stub, b.stubSize);
    memcpy(&nds->MainRAM[b.hook & nds->MainRAMMask], want, 8);
    if (nds->IsJITEnabled()) nds->JIT.ResetBlockCache();   // the code changed under the recompiler
}

bool partyAt(NDS* nds, u32 p)
{
    return p >= 0x02000000 && p < 0x02400000 && ram32(nds, p) == 6 && ram32(nds, p + 4) <= 6;
}

// The battle's parameters: battleType 1 (a trainer battle), then four parties (capacity 6).
u32 dsBattleFind(NDS* nds)
{
    for (u32 a = 0x02100000; a < 0x023F0000; a += 4)
    {
        if (ram32(nds, a) != 1) continue;
        if (partyAt(nds, ram32(nds, a + 4)) && partyAt(nds, ram32(nds, a + 8)) && partyAt(nds, ram32(nds, a + 12)) &&
            partyAt(nds, ram32(nds, a + 16)))
            return a;
    }
    return 0;
}

// A name in the fourth generation's letters (0x121 digits, 0x12B capitals, 0x1DE space).
void dsBattleName(NDS* nds, u32 at, const std::string& name)
{
    int n = 0;
    for (char c : name)
    {
        if (n >= 7) break;
        u16 v = 0;
        if (c >= 'A' && c <= 'Z') v = (u16)(0x12B + (c - 'A'));
        else if (c >= 'a' && c <= 'z') v = (u16)(0x145 + (c - 'a'));
        else if (c >= '0' && c <= '9') v = (u16)(0x121 + (c - '0'));
        else if (c == ' ') v = 0x1DE;
        else continue;
        wr16(&nds->MainRAM[(at + n * 2) & nds->MainRAMMask], v);
        n++;
    }
    if (n == 0) return;
    wr16(&nds->MainRAM[(at + n * 2) & nds->MainRAMMask], 0xFFFF);
}

// The linked battle's parameters, once the game has built them and before the battle reads them:
// a link battle played as a video, this player's side, the same seed, the two parties in the
// order of the link (the one who asked first) and the same place (weather, terrain).
void dsLinkSetup(NDS* nds)
{
    DsBattleState& b = gBattle;
    const DsLinkAt& l = *b.lk;
    const u32 dto = b.dto;
    if (l.video)
    {
        ramW(nds, dto, ram32(nds, dto) | 0x80000000u | 0x4u);              // BATTLE_TYPE_LINK
        ramW(nds, dto + l.dtoStatus, ram32(nds, dto + l.dtoStatus) | 0x10u);   // BATTLE_STATUS_RECORDING
        ramW(nds, dto + l.dtoSeed, b.seed);
        wr16(&nds->MainRAM[(dto + l.dtoNet) & nds->MainRAMMask], (u16)b.role);
    }
    else
        ramW(nds, dto, ram32(nds, dto) | 0x80000000u | 0x80u);             // BATTLE_TYPE_FRONTIER: no experience, the Set style
    ramW(nds, dto + l.dtoBackground, 0);
    ramW(nds, dto + l.dtoTerrain, 0);
    ramW(nds, dto + l.dtoWeather, 0);
    const u32 mine = ram32(nds, dto + 4), theirs = ram32(nds, dto + 8);
    const u32 infoMine = ram32(nds, dto + l.dtoInfo), infoTheirs = ram32(nds, dto + l.dtoInfo + 4);
    u32 put = theirs, putInfo = infoTheirs, putTrainer = dto + 0x5C;
    if (b.role == 1)
    {
        // This player is the second: its own party and name go second, the other's first.
        memmove(&nds->MainRAM[(theirs + 4) & nds->MainRAMMask], &nds->MainRAM[(mine + 4) & nds->MainRAMMask], 4 + 6 * 236);
        memmove(&nds->MainRAM[infoTheirs & nds->MainRAMMask], &nds->MainRAM[infoMine & nds->MainRAMMask], 0x20);
        put = mine;
        putInfo = infoMine;
        putTrainer = dto + 0x28;
    }
    ramW(nds, put + 4, (u32)b.theirs.size());
    for (size_t i = 0; i < b.theirs.size(); i++)
        memcpy(&nds->MainRAM[(put + 8 + (u32)i * 236) & nds->MainRAMMask], b.theirs[i].data(), 236);
    dsBattleName(nds, putInfo, b.name);
    dsBattleName(nds, putTrainer + 0x14, b.name);
    // Without a video (Diamond and Pearl), the second player sees the other one with its own
    // player's class (slot 0, the hero: « Dresseur »), the first one with the class of the
    // trainer taken over (a Youngster).  The same class on both sides: the player's (TrainerData
    // +1, the class gives the picture too).
    if (!l.video && b.role == 0)
        nds->MainRAM[(putTrainer + 1) & nds->MainRAMMask] = nds->MainRAM[(dto + 0x28 + 1) & nds->MainRAMMask];
}

// No video (Diamond and Pearl): the battle draws from the game's generator (LCRandom), which the
// game also turns every frame and the touch screen uses: the battle's calls are sent through a
// small ramp (in the unused fourth battler's input, a singles battle) to the game's generator on a
// given state, the seed of the link.  The overlay is loaded anew for each battle.
u32 dsFind(NDS* nds, const u8* pat, size_t n)
{
    for (u32 a = 0x02000000; a < 0x02100000; a += 2)
        if (!memcmp(&nds->MainRAM[a & nds->MainRAMMask], pat, n)) return a;
    return 0;
}

void dsLinkRng(NDS* nds, const DsLinkAt& l, u32 ctx, u32 seed)
{
    static const u8 kLcRandom[] = { 0x05, 0x49, 0x06, 0x48, 0x0A, 0x68, 0x13, 0x1C, 0x43, 0x43, 0x05, 0x48, 0x18, 0x18, 0x08, 0x60, 0x00, 0x0C, 0x00, 0x04, 0x00, 0x0C, 0x70, 0x47 };
    static const u8 kLcOn[] = { 0x02, 0x68, 0x05, 0x49, 0x13, 0x1C, 0x4B, 0x43, 0x04, 0x49, 0x59, 0x18, 0x01, 0x60, 0x08, 0x0C, 0x00, 0x04, 0x00, 0x0C, 0x70, 0x47 };
    const u32 lc = dsFind(nds, kLcRandom, sizeof(kLcRandom)), on = dsFind(nds, kLcOn, sizeof(kLcOn));
    if (!lc || !on) return;
    const u32 ramp = ctx + l.ctxIo + 0x300 + 0x80;
    const u16 code[4] = { 0x4801, 0x4B02, 0x4718, 0x46C0 };   // ldr r0,[state]; ldr r3,[fn]; bx r3
    for (int i = 0; i < 4; i++) wr16(&nds->MainRAM[(ramp + 2 * i) & nds->MainRAMMask], code[i]);
    ramW(nds, ramp + 8, ramp + 16);
    ramW(nds, ramp + 12, on | 1);
    ramW(nds, ramp + 16, seed);
    for (u32 a = l.rngLo; a < l.rngHi; a += 2)
    {
        const u16 h1 = ram16(nds, a), h2 = ram16(nds, a + 2);
        if ((h1 & 0xF800) != 0xF000 || (h2 & 0xF800) != 0xF800) continue;
        s32 off = (s32)(((h1 & 0x7FF) << 12) | ((h2 & 0x7FF) << 1));
        if (off & 0x400000) off -= 0x800000;
        if (a + 4 + off != lc) continue;
        const s32 to = (s32)ramp - (s32)(a + 4);
        wr16(&nds->MainRAM[a & nds->MainRAMMask], (u16)(0xF000 | ((to >> 12) & 0x7FF)));
        wr16(&nds->MainRAM[(a + 2) & nds->MainRAMMask], (u16)(0xF800 | ((to >> 1) & 0x7FF)));
    }
    if (nds->IsJITEnabled()) nds->JIT.ResetBlockCache();
}

// Each frame of a linked battle: the menus given once the battlers exist, this player's choices
// out when the game has them all, the other's put where the game waits for them.
void dsLinkTick(NDS* nds)
{
    DsBattleState& b = gBattle;
    const DsLinkAt& l = *b.lk;
    const auto inRam = [](u32 a) { return a >= 0x02000000 && a < 0x02400000; };
    if (!b.bs)
    {
        const u32 type = ram32(nds, b.dto);
        for (u32 a = 0x02100000; a < 0x023F0000 - 0x3000; a += 4)
        {
            if (ram32(nds, a + l.bsMax) != 2 || !inRam(ram32(nds, a + l.bsCtx))) continue;
            if (l.video ? (ram32(nds, a + l.bsSeed) == b.seed && a + l.bsSeed != b.dto + l.dtoSeed)
                        : (ram32(nds, a + 0x28) == type && inRam(ram32(nds, a + l.bsBattlers)) && a + 0x28 != b.dto))
            {
                b.bs = a;
                break;
            }
        }
        if (!b.bs) return;
    }
    const u32 bs = b.bs;
    const int me = b.role, other = 1 - b.role;
    const u32 bat[2] = { ram32(nds, bs + l.bsBattlers), ram32(nds, bs + l.bsBattlers + 4) };
    if (!inRam(bat[0]) || !inRam(bat[1]) || !inRam(ram32(nds, bat[me]))) return;
    if (!b.patched)
    {
        for (int k = 0; k < 6; k++)
        {
            ramW(nds, bat[me] + 4 * k, l.player[k]);
            ramW(nds, bat[other] + 4 * k, l.link[k]);
        }
        nds->MainRAM[(bat[me] + l.btBoot) & nds->MainRAMMask] = 0;
        nds->MainRAM[(bat[other] + l.btBoot) & nds->MainRAMMask] = 2;
        if (l.video)
        {
            if (ram32(nds, bs + l.bsStop) == 0) ramW(nds, bs + l.bsStop, 1);   // the video's stop button is never made
        }
        else
        {
            // A plain battle shows battler 0 as the player's: the second player sees it from the
            // other side, as a link battle would.
            nds->MainRAM[(bat[me] + l.btType) & nds->MainRAMMask] = 0;
            nds->MainRAM[(bat[other] + l.btType) & nds->MainRAMMask] = 1;
            const u32 c = ram32(nds, bs + l.bsCtx);
            if (inRam(c)) dsLinkRng(nds, l, c, b.seed);
        }
        b.patched = true;
    }
    const u32 ctx = ram32(nds, bs + l.bsCtx);
    if (!inRam(ctx)) return;
    const u32 command = ram32(nds, ctx + 8);
    if (l.video && command >= l.ctlResult && ram32(nds, bs + l.bsStop) == 1) ramW(nds, bs + l.bsStop, 0);   // before the game frees it
    if (b.gone && !b.goneDone && command < l.ctlResult)
    {
        // The other left (or gave up): this player wins, the game ends the battle at its next step.
        if (ram8(nds, bs + l.bsResult) == 0) nds->MainRAM[(bs + l.bsResult) & nds->MainRAMMask] = 1;
        b.goneDone = true;
    }
    if (b.quitMe && !b.goneDone && command < l.ctlResult)
    {
        // This player gave up (FUITE, no video): a frontier battle does not end on it by itself,
        // the loss is written the same way (BATTLE_RESULT_LOSE).
        if (ram8(nds, bs + l.bsResult) == 0) nds->MainRAM[(bs + l.bsResult) & nds->MainRAMMask] = 2;
        b.goneDone = true;
    }
    const auto send = [&](const std::vector<u32>& values) {
        std::vector<u8> m{ 2, (u8)values.size() };
        for (u32 v : values)
            for (int k = 0; k < 4; k++) m.push_back((u8)(v >> (8 * k)));
        b.out.push_back(std::move(m));
    };
    // The turn's choices, once this player's are final (as the game records them for a video).
    const u8 state = ram8(nds, ctx + me);
    if (!l.video)
    {
        // What the game records for a video, from the questions this player has seen this turn.
        if (state == l.stCmd) b.asked |= 1;
        else if (state == l.stMove) b.asked |= 2;
        else if (state == l.stTarget) b.asked |= 4;
        else if (state == l.stRun) b.asked |= 8;
    }
    if (state == l.stEnd && !b.turnSent)
    {
        b.turnSent = true;
        const u32 act = ctx + l.ctxActions + 16 * me;
        const u32 pick = ram32(nds, act);
        const u8 flags = l.video ? ram8(nds, ctx + l.ctxRecorded + me) : b.asked;
        b.asked = 0;
        std::vector<u32> v;
        if (pick != l.ctlMoveEnd && pick >= 13 && pick <= 16)   // not BATTLE_CONTROL_MOVE_END
        {
            if (flags & 1) v.push_back(pick - 13 + 1);       // the command
            if (pick == 13)
            {
                if (flags & 2) v.push_back(ram32(nds, act + 8));         // the move (slot + 1)
                if (flags & 4) v.push_back(ram32(nds, act + 4) + 1);     // the target
            }
            else if (pick == 15)
                v.push_back(ram32(nds, act + 8) + 1);                     // the Pokémon sent
            else if (pick == 16 && !l.video && (flags & 8))
            {
                // FUITE: a forfeit here, but the other's game would see the other side run (its
                // Pokémon taken back): it is told to end the battle instead.
                v.clear();
                v.push_back(0xFFFFFFFFu);
                b.quitMe = true;
            }
        }
        if (!v.empty()) send(v);
    }
    else if (state != l.stEnd)
        b.turnSent = false;
    // A replacement for a fainted Pokémon, once chosen.
    const u32 cursor = ram32(nds, ctx + l.ctxCursor);
    const u32 op = cursor < 400 ? ram32(nds, ctx + l.ctxScript + 4 * cursor) : 0;
    const bool switchMe = ram32(nds, ctx + l.ctxFlags + 4 * me) & 1;
    const bool switchOther = ram32(nds, ctx + l.ctxFlags + 4 * other) & 1;
    // The game takes the answer and goes on in the same frame: armed while it waits with nothing,
    // the answer is read once there (it stays until the next question to this player).
    const u8 ioMe = ram8(nds, ctx + l.ctxIo + 0x100 * me);
    if (switchMe && op == l.opWaitMon && ioMe == 0)
        b.switchArmed = true;
    else if (b.switchArmed && ioMe)
    {
        b.switchArmed = false;
        send({ ioMe });
    }
    if (!b.in.empty() && b.in.front() == 0xFFFFFFFFu)
    {
        b.in.pop_front();          // the other gave up
        b.gone = true;
    }
    // The other's next choice, where the game waits for it.
    const u32 io = ctx + l.ctxIo + 0x100 * other;
    if (!b.in.empty() && ram8(nds, io) == 0)
    {
        const u8 so = ram8(nds, ctx + other);
        if (so == l.stCmd || so == l.stMove || so == l.stTarget || so == l.stParty || (switchOther && op == l.opWaitMon))
        {
            ramW(nds, io, b.in.front());
            b.in.pop_front();
        }
    }
}

// Each frame of a linked fifth generation battle (Ds5LinkAt).
void ds5LinkTick(NDS* nds)
{
    DsBattleState& b = gBattle;
    const Ds5LinkAt& l = *b.lk5;
    const auto inRam = [](u32 a) { return a >= 0x02000000 && a < 0x02400000; };
    const u32 setup = b.dto;
    if (!b.mm)
    {
        // The main module, once its two clients exist (each points back at it).
        for (u32 a = 0x02100000; a < 0x023F0000; a += 4)
        {
            if (ram32(nds, a) != setup) continue;
            const u32 c0 = ram32(nds, a + l.mmClients), c1 = ram32(nds, a + l.mmClients + 4);
            if (inRam(c0) && inRam(c1) && ram32(nds, c0) == a && ram32(nds, c1) == a)
            {
                b.mm = a;
                break;
            }
        }
        if (!b.mm) return;
    }
    const u32 mm = b.mm;
    if (b.stage5 == 0)
    {
        // Every copy of the battle's random state (the module's, the server's, the calculator's,
        // the clients'), all still the same: the seed of the link instead.
        u8 cur[24], want[24];
        memcpy(cur, &nds->MainRAM[(mm + l.mmRand) & nds->MainRAMMask], 24);
        const u64 x = b.seed, mul = 0x5D588B656C078965ull, add = 0x269EC3ull;
        memcpy(want, &x, 8);
        memcpy(want + 8, &mul, 8);
        memcpy(want + 16, &add, 8);
        for (u32 a = 0x02000000; a + 24 <= 0x02400000; a += 4)
            if (!memcmp(&nds->MainRAM[a & nds->MainRAMMask], cur, 24)) memcpy(&nds->MainRAM[a & nds->MainRAMMask], want, 24);
        nds->MainRAM[(mm + l.mmSetStyle) & nds->MainRAMMask] = 1;          // the Set style for both
        ramW(nds, mm + l.mmChatter, 0);                                     // no Chatter volume for either
        b.local5 = ram32(nds, mm + l.mmClients);                            // the player's client (the view's)
        b.remote5 = ram32(nds, mm + l.mmClients + 4);                       // the AI's, stopped
        nds->MainRAM[(b.remote5 + l.clMainSeq) & nds->MainRAMMask] = 0xFF;
        if (b.role == 1)
        {
            // The trainers by client: the other first.
            u8 t[0x40];
            const u32 t0 = mm + l.mmTrainers, t1 = t0 + l.trainerSize;
            memcpy(t, &nds->MainRAM[t0 & nds->MainRAMMask], l.trainerSize);
            memcpy(&nds->MainRAM[t0 & nds->MainRAMMask], &nds->MainRAM[t1 & nds->MainRAMMask], l.trainerSize);
            memcpy(&nds->MainRAM[t1 & nds->MainRAMMask], t, l.trainerSize);
        }
        b.stage5 = 1;
    }
    if (b.stage5 == 1)
    {
        const u32 core = ram32(nds, mm + l.mmView);
        if (!inRam(core)) return;
        if (b.role == 1)
        {
            // The view's client becomes client 1 (the server keeps its adapters by place).
            const u32 a = b.local5, r = b.remote5;
            const u32 pa = ram32(nds, a + l.clParty), pr = ram32(nds, r + l.clParty);
            const u32 da = ram32(nds, a + l.clAdapter), dr = ram32(nds, r + l.clAdapter);
            ramW(nds, a + l.clParty, pr);
            ramW(nds, r + l.clParty, pa);
            ramW(nds, a + l.clAdapter, dr);
            ramW(nds, r + l.clAdapter, da);
            nds->MainRAM[(a + l.clId) & nds->MainRAMMask] = 1;
            nds->MainRAM[(a + l.clId2) & nds->MainRAMMask] = 1;
            nds->MainRAM[(r + l.clId) & nds->MainRAMMask] = 0;
            nds->MainRAM[(r + l.clId2) & nds->MainRAMMask] = 0;
            ramW(nds, mm + l.mmClients, r);
            ramW(nds, mm + l.mmClients + 4, a);
            nds->MainRAM[(core + l.coreId) & nds->MainRAMMask] = 1;
            const u32 scu = ram32(nds, core + l.coreScu);
            if (inRam(scu)) nds->MainRAM[(scu + l.scuId) & nds->MainRAMMask] = 1;
            // The texts' work (in the battle's code, below the module): its main module and
            // party container first, the client it speaks for further on.
            for (u32 w = 0x02100000; w < mm; w += 4)
                if (ram32(nds, w) == mm && ram32(nds, w + 4) == mm + l.mmPokeCon && inRam(ram32(nds, w + 8)))
                {
                    ramW(nds, w + l.strId, 1);
                    break;
                }
        }
        b.stage5 = 2;
    }
    const u32 adL = ram32(nds, b.local5 + l.clAdapter), adR = ram32(nds, b.remote5 + l.clAdapter);
    if (!inRam(adL) || !inRam(adR)) return;
    const auto choice = [](u16 cmd) { return cmd >= 2 && cmd <= 7; };
    b.ask5 = (ram8(nds, adL + 0xC) & 0xF) == 0 ? ram16(nds, adL + 0x10) : 0;
    // This player's answer, once given.
    if ((ram8(nds, adL + 0xC) & 0xF) == 1 && choice(ram16(nds, adL + 0x10)) && ram8(nds, adL + 0xF) != 0xEE)
    {
        const u32 data = ram32(nds, adL + 4), size = ram32(nds, adL + 8);
        std::vector<u8> m{ 3, 0 };
        if (inRam(data))
            for (u32 i = 0; i < size / 4 && i < 3; i++)
            {
                const u32 v = ram32(nds, data + 4 * i);
                for (int k = 0; k < 4; k++) m.push_back((u8)(v >> (8 * k)));
                m[1]++;
                if ((v & 0xF) == 4 && !b.quit5) b.quit5 = 1;   // FUITE: this player gives up
            }
        b.out.push_back(std::move(m));
        nds->MainRAM[(adL + 0xF) & nds->MainRAMMask] = 0xEE;
    }
    // The stopped client's question: the other player's answer, or an empty one.
    const u16 cmd = ram16(nds, adR + 0x10);
    if ((ram8(nds, adR + 0xC) & 0xF) == 0 && cmd)
    {
        const u32 r = b.remote5;
        if (choice(cmd))
        {
            std::vector<u32> v;
            if (!b.in5.empty())
            {
                v = std::move(b.in5.front());
                b.in5.pop_front();
            }
            else if (b.gone)
                v = { 4 };          // the other left: a forfeit (a facility battle's escape)
            else
                return;
            if (v.empty()) v = { 0 };
            if ((v[0] & 0xF) == 4 && !b.quit5) b.quit5 = 2;
            for (size_t i = 0; i < v.size() && i < 3; i++) ramW(nds, r + l.clActions + 4 * (u32)i, v[i]);
            ramW(nds, adR + 4, r + l.clActions);
            ramW(nds, adR + 8, 4 * (u32)std::min<size_t>(v.size(), 3));
        }
        else
        {
            ramW(nds, r + l.clDummy, 0);
            ramW(nds, adR + 4, r + l.clDummy);
            ramW(nds, adR + 8, 4);
        }
        nds->MainRAM[(adR + 0xC) & nds->MainRAMMask] = (u8)((ram8(nds, adR + 0xC) & 0xF0) | 1);
    }
}

void dsBattleTick(NDS* nds)
{
    DsBattleState& b = gBattle;
    if (b.phase == DsBattleState::Off || !b.at) return;
    b.frames++;
    const u32 mbox = b.at->base;
    if (b.at->gen5)
    {
        const auto inRam = [](u32 a) { return a >= 0x02000000 && a < 0x02400000; };
        if (b.phase == DsBattleState::Requested)
        {
            const u32 setup = ram32(nds, mbox + 0x14);
            if (inRam(setup))
            {
                // Built at once with its party: a facility battle copies nothing back (party,
                // money, Pokédex), and the event was made without blackout.
                ramW(nds, setup, 2);
                const u32 enemy = ram32(nds, setup + 0x28);
                if (inRam(enemy))
                {
                    ramW(nds, enemy + 4, (u32)b.theirs.size());
                    for (size_t i = 0; i < b.theirs.size(); i++)
                        memcpy(&nds->MainRAM[(enemy + 8 + (u32)i * 220) & nds->MainRAMMask], b.theirs[i].data(), 220);
                }
                // The trainer's name: setup+0x4C points at the trainer, whose StrBuf (its length at
                // +2, UTF-16 from +8) is at +0x14.
                const u32 trainer = ram32(nds, setup + 0x4C);
                const u32 str = inRam(trainer) ? ram32(nds, trainer + 0x14) : 0;
                if (inRam(str))
                {
                    int n = 0;
                    for (char c : b.name)
                    {
                        if (n >= 7) break;
                        if ((unsigned char)c < 0x20 || (unsigned char)c > 0x7E) continue;
                        wr16(&nds->MainRAM[(str + 8 + n * 2) & nds->MainRAMMask], (u16)c);
                        n++;
                    }
                    if (n)
                    {
                        wr16(&nds->MainRAM[(str + 8 + n * 2) & nds->MainRAMMask], 0xFFFF);
                        wr16(&nds->MainRAM[(str + 2) & nds->MainRAMMask], (u16)n);
                    }
                }
                if (const Ds5LinkAt* l = b.lk5)
                {
                    // Linked: this player's place (its party there, the other's at the other), and
                    // the same ground and weather for both.
                    nds->MainRAM[(setup + l->setupPc) & nds->MainRAMMask] = (u8)b.role;
                    ramW(nds, setup + l->setupTerrain, 0);
                    nds->MainRAM[(setup + l->setupWeather) & nds->MainRAMMask] = 0;
                }
                b.dto = setup;
                b.gsys = ram32(nds, mbox + 0x18);
                b.started = false;
                b.last = -1;
                b.phase = DsBattleState::Fighting;
                b.frames = 0;
            }
            else if (b.frames > 240)
            {
                b.phase = DsBattleState::Off;
                b.reported = 0;
            }
            return;
        }
        // The result is 1 from the start: only read once the field has closed for the battle,
        // while the setup still lives (it is freed, zeros, at the end).
        const u32 field = inRam(b.gsys) ? ram32(nds, b.gsys + 0x20) : 0;
        const u32 event = inRam(b.gsys) ? ram32(nds, b.gsys + 0x18) : 0;
        if (!b.started && !field) b.started = true;
        if (b.started && ram32(nds, b.dto) == 2)
        {
            b.last = (int)ram32(nds, b.dto + b.at->resultAt);
            if (b.lk5) ds5LinkTick(nds);
        }
        if ((b.started && !event && field) || b.frames > 60 * 60 * 30 || (!b.started && !event && b.frames > 600))
        {
            b.phase = DsBattleState::Off;
            // A forfeit ends the battle as an escape (3) on both sides: the one who gave up (or
            // left) loses.
            b.reported = !b.started ? 0 : b.quit5 ? (b.quit5 == 1 ? 2 : 1) : b.last == 1 ? 1 : b.last == 0 ? 2 : 3;
            dsLinkReset();
        }
        return;
    }
    if (b.phase == DsBattleState::Requested)
    {
        if (b.frames < 2) return;
        if (!b.dto)
        {
            b.dto = dsBattleFind(nds);
            // At once: whatever happens next, nothing of this battle is copied back.
            if (b.dto) ramW(nds, b.dto, ram32(nds, b.dto) | 0x80000000u);
        }
        // The game builds the trainer's party over a few frames (seen in the lab: written too
        // early, it is wiped or the trainer's Pokémon come after the player's): its size has to
        // stay the same a while before the other player's party replaces it.
        const u32 enemy = b.dto ? ram32(nds, b.dto + 8) : 0;
        const u32 count = enemy ? ram32(nds, enemy + 4) : 0;
        if (count > 0 && count <= 6 && count == b.lastCount)
            b.stable++;
        else
            b.stable = 0;
        b.lastCount = count;
        if (b.dto && b.stable >= 8)
        {
            ramW(nds, b.dto, ram32(nds, b.dto) | 0x80000000u);        // BATTLE_TYPE_DEBUG: nothing copied back
            if (b.lk)
                dsLinkSetup(nds);
            else
            {
                ramW(nds, enemy + 4, (u32)b.theirs.size());
                for (size_t i = 0; i < b.theirs.size(); i++)
                    memcpy(&nds->MainRAM[(enemy + 8 + (u32)i * 236) & nds->MainRAMMask], b.theirs[i].data(), 236);
                dsBattleName(nds, b.dto + 0x5C + 0x14, b.name);
            }
            ramW(nds, b.dto + 0x14, 0);                                // no result left from the last battle
            b.phase = DsBattleState::Fighting;
            b.frames = 0;
        }
        else if (b.frames > 120)
        {
            if (b.dto)
            {
                b.phase = DsBattleState::Fighting;   // the trainer's own party, but nothing kept after
                b.frames = 0;
                b.lk = nullptr;                      // and no link: the other's game would wait for nothing
            }
            else
            {
                b.phase = DsBattleState::Off;       // never started: nothing to put back
                b.reported = 0;
            }
        }
        return;
    }
    // Fighting: the result, as soon as the game writes it; a loss read as a win (no blackout).
    if (b.lk) dsLinkTick(nds);
    const u32 result = ram32(nds, b.dto + 0x14);
    if (result == 2)
    {
        ramW(nds, b.dto + 0x14, 1);
        b.outcome = 2;
    }
    else if (result == 1 && b.outcome < 0)
        b.outcome = 1;
    if (ram32(nds, mbox + 12) == 1 || b.frames > 60 * 60 * 30)
    {
        b.phase = DsBattleState::Off;
        b.reported = b.quitMe ? 2 : b.goneDone ? 1 : b.outcome > 0 ? b.outcome : 3;
        dsLinkReset();
    }
}

} // namespace

struct DsTrade : CoopTrade::Game
{
    bool free() override
    {
        NDS* nds = gTrade.nds;
        if (!nds || !gC.local.valid || !gC.local.field || !sysOk(nds)) return false;
        if (gL->gen4)   // no script running, no text box
            return ram32(nds, gC.sysPtr + kFsTaskman) == 0 && !(gL->fs->textbox && ((ram8(nds, gC.sysPtr + gL->fs->textbox) >> 6) & 1));
        return ram32(nds, ram32(nds, gC.sysPtr) + kSysEvent) == 0;
    }
    int facing() override { return facedPlayer(); }
    // The bubbles are drawn over the partners and the hero (DrawOverlay): SALUER in the menu.
    bool canEmote() override { return true; }
    std::string peerName(int peer) override
    {
        if (peer < 1 || peer > 8 || !gC.remotes[peer].active) return std::string();
        return gC.remotes[peer].name[0] ? gC.remotes[peer].name : "JOUEUR";
    }
    bool party(std::vector<CoopTrade::Mon>& out) override
    {
        std::vector<ModNuzlocke::TradeMon> mons;
        if (!ModNuzlocke::TradeParty(gTrade.nds, mons)) return false;
        out.clear();
        for (ModNuzlocke::TradeMon& m : mons)
        {
            CoopTrade::Mon t;
            t.name = CoopTrade::caps(m.name);
            t.level = m.level;
            t.egg = m.egg;
            t.fit = m.fit;
            t.data = std::move(m.data);
            out.push_back(std::move(t));
        }
        return true;
    }
    bool valid(const std::vector<u8>& data) override { return ModNuzlocke::TradeValid(gTrade.nds, data.data(), (int)data.size()); }
    // The Pokémon received goes into the Pokédex (not told to the others as a capture), and
    // evolves if its species does by trade.
    bool give(int slot, const std::vector<u8>& data) override
    {
        gTrade.evolvedName.clear();
        std::vector<ModNuzlocke::TradeMon> mons;
        std::vector<u8> sent;
        if (ModNuzlocke::TradeParty(gTrade.nds, mons) && slot >= 0 && slot < (int)mons.size()) sent = mons[slot].data;
        if (!ModNuzlocke::TradeGive(gTrade.nds, slot, data.data(), (int)data.size())) return false;
        if (const int species = ModNuzlocke::TradeRegister(gTrade.nds, data.data(), (int)data.size()))
            gTrade.news.quietly((u16)species);
        if (const int target = ModNuzlocke::TradeEvolve(gTrade.nds, slot, sent.empty() ? nullptr : sent.data(), (int)data.size()))
        {
            gTrade.news.quietly((u16)target);
            gTrade.evolvedName = CoopNames::Species(target);
        }
        return true;
    }
    std::string evolved() override { return gTrade.evolvedName; }
    // Black 2 and White 2 hold the same Pokémon, the first games of the generation do not (forms).
    uint32_t family() const override { return gL->family; }
    const char* battleHint() const override
    {
        return "PAS ENCORE DE COMBAT\nDANS CE JEU";
    }
    bool canBattle() override { return gTrade.nds && dsBattleAt(gTrade.nds); }
    // The link's first words: this game's battle engine (0: no real one against one here) and,
    // from the one who asked, the battle's seed.  Then the choices (2, count, values).
    void battleLinkRole(int id) override
    {
        DsBattleState& b = gBattle;
        if (b.phase != DsBattleState::Off || id == b.role) return;
        b.role = id;
        b.helloSent = false;
        if (id == 0 && !b.seedKnown)
        {
            std::random_device rd;
            b.seed = rd() ^ (u32)SDL_GetTicks() * 2654435761u;
            if (!b.seed) b.seed = 1;
            b.seedKnown = true;
        }
    }
    bool battleLinkOut(std::vector<u8>& out) override
    {
        DsBattleState& b = gBattle;
        if (!b.helloSent && b.role >= 0)
        {
            out = { 1, (u8)(gTrade.nds ? linkEngine(gTrade.nds) : 0), (u8)b.role, (u8)b.seed, (u8)(b.seed >> 8), (u8)(b.seed >> 16), (u8)(b.seed >> 24) };
            b.helloSent = true;
            return true;
        }
        if (b.out.empty()) return false;
        out = std::move(b.out.front());
        b.out.pop_front();
        return true;
    }
    void battleLinkIn(const std::vector<u8>& data) override
    {
        DsBattleState& b = gBattle;
        if (data.size() >= 7 && data[0] == 1)
        {
            b.peerEngine = data[1];
            if (data[2] == 0)
            {
                b.seed = (u32)data[3] | (u32)data[4] << 8 | (u32)data[5] << 16 | (u32)data[6] << 24;
                b.seedKnown = true;
            }
        }
        else if (data.size() >= 2 && data[0] == 3 && data.size() >= 2u + 4u * data[1])
        {
            std::vector<u32> v;
            for (int i = 0; i < data[1]; i++)
            {
                const u8* p = &data[2 + 4 * i];
                v.push_back((u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24);
            }
            b.in5.push_back(std::move(v));
        }
        else if (data.size() >= 2 && data[0] == 2 && data.size() >= 2u + 4u * data[1])
        {
            for (int i = 0; i < data[1]; i++)
            {
                const u8* p = &data[2 + 4 * i];
                b.in.push_back((u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24);
            }
        }
    }
    void battlePeerGone() override { gBattle.gone = true; }
    void battleLinkNew() override
    {
        if (gBattle.phase == DsBattleState::Off) dsLinkReset();
    }
    bool startBattle(const std::vector<CoopTrade::Mon>& theirs, const std::string& name) override
    {
        NDS* nds = gTrade.nds;
        if (!canBattle() || gBattle.phase != DsBattleState::Off || !free()) return false;
        // A real one against one when both games have the same battle engine: wait for the
        // other's first words (and the seed).
        const int engine = linkEngine(nds);
        if (engine && (gBattle.peerEngine < 0 || !gBattle.seedKnown)) return false;
        bool lk = engine && gBattle.peerEngine == engine;
        std::vector<std::vector<u8>> team;
        for (const CoopTrade::Mon& m : theirs)
        {
            const bool ok = m.data.size() == (gBattle.at->gen5 ? 220u : 236u) && team.size() < 6 &&
                            ModNuzlocke::TradeValid(nds, m.data.data(), (int)m.data.size());
            if (ok && (!m.egg || lk)) team.push_back(m.data);   // linked: the whole party, in its order
            else if (lk) lk = false;
        }
        if (lk && team.size() != theirs.size()) lk = false;
        if (!lk)
        {
            // Without the link: the other's party played by the game (no eggs).
            team.clear();
            for (const CoopTrade::Mon& m : theirs)
                if (m.data.size() == (gBattle.at->gen5 ? 220u : 236u) && !m.egg && team.size() < 6 &&
                    ModNuzlocke::TradeValid(nds, m.data.data(), (int)m.data.size()))
                    team.push_back(m.data);
        }
        if (team.empty()) return false;
        gBattle.lk = lk ? dsLinkAt(nds) : nullptr;
        gBattle.lk5 = lk ? ds5LinkAt(nds) : nullptr;
        gBattle.mm = 0;
        gBattle.stage5 = 0;
        gBattle.local5 = gBattle.remote5 = 0;
        gBattle.bs = 0;
        gBattle.patched = false;
        gBattle.turnSent = gBattle.switchArmed = false;
        gBattle.gone = gBattle.goneDone = false;
        const DsBattleAt& at = *gBattle.at;
        dsBattleInstall(nds, at);
        ramW(nds, at.base + 12, 0);
        ramW(nds, at.base + 8, 0);
        if (at.gen5)
            for (u32 o = 0x10; o < 0x20; o += 4) ramW(nds, at.base + o, 0);   // no setup of the last battle
        ramW(nds, at.base, (u32)at.trainer + 1);      // the routine starts it at the next task-free frame
        gBattle.theirs = std::move(team);
        gBattle.name = name;
        gBattle.dto = 0;
        gBattle.lastCount = 0;
        gBattle.stable = 0;
        gBattle.outcome = -1;
        gBattle.reported = -1;
        gBattle.frames = 0;
        gBattle.phase = DsBattleState::Requested;
        return true;
    }
    int battleOutcome() override
    {
        if (gBattle.phase != DsBattleState::Off) return -1;
        const int o = gBattle.reported < 0 ? 0 : gBattle.reported;
        gBattle.reported = -1;
        return o;
    }
};

void advanceRemote(Remote& r, u32 now)
{
    if (r.samples.empty()) return;
    u32 playback = now - (u32)r.offsetMin - kDelayMs;

    // s0: newest sample at or before the playback time; s1: the next one.
    size_t i1 = 0;
    while (i1 < r.samples.size() && (s32)(r.samples[i1].senderMs - playback) <= 0) i1++;
    const Sample& s0 = r.samples[i1 ? i1 - 1 : 0];
    const Sample& s1 = (i1 < r.samples.size()) ? r.samples[i1] : s0;

    float t = 0;
    if (&s0 != &s1 && s1.senderMs != s0.senderMs)
        t = std::clamp((float)(s32)(playback - s0.senderMs) / (float)(s32)(s1.senderMs - s0.senderMs), 0.f, 1.f);
    if (i1 == 0) t = 0;

    float x0 = s0.x / 4096.f, y0 = s0.y / 4096.f, z0 = s0.z / 4096.f;
    float x1 = s1.x / 4096.f, y1 = s1.y / 4096.f, z1 = s1.z / 4096.f;
    bool jump = s0.zone != s1.zone || fabsf(x1 - x0) + fabsf(z1 - z0) > 64.f;
    float nx, ny, nz;
    if (jump) { const Sample& s = (t < 0.5f) ? s0 : s1; nx = s.x / 4096.f; ny = s.y / 4096.f; nz = s.z / 4096.f; }
    else { nx = x0 + (x1 - x0) * t; ny = y0 + (y1 - y0) * t; nz = z0 + (z1 - z0) * t; }

    const Sample& cur = (t < 0.5f) ? s0 : s1;
    float moved = r.havePos ? fabsf(nx - r.x) + fabsf(nz - r.z) : 0;
    if (moved > 32.f) moved = 0;
    r.x = nx; r.y = ny; r.z = nz; r.havePos = true;
    r.zone = cur.zone;
    r.dir = cur.dir;
    r.flags = cur.flags;
    r.motion = cur.motion;
    if (r.motion == 0 && moved < 0.01f) r.phase = 0;
    else r.phase += moved;

    // Keep one sample older than the playback time, drop the rest.
    while (r.samples.size() > 2 && (s32)(r.samples[1].senderMs - playback) <= 0) r.samples.pop_front();
}

int heroFrameIndex(const Remote& r);

// A set's frames in ARGB, its clothes in an outfit colour (0: the game's own).
const std::vector<u32>& spriteFrames(bool cycling, int gender, int colour)
{
    Assets& a = gC.assets;
    const SpriteSet& set = cycling ? a.bike[gender] : a.hero[gender];
    const u32 key = (cycling ? 0x10000u : 0) | ((u32)gender << 8) | (u32)colour;
    auto it = a.argb.find(key);
    if (it != a.argb.end()) return it->second;
    std::vector<u32>& out = a.argb[key];
    u32 lut[256] = {};
    for (size_t i = 0; i < set.palette.size() && i < 256; i++)
    {
        u16 c = set.palette[i];
        if (i < 16 && ((gL->outfit[gender] >> i) & 1)) c = CoopLook::recolor(c, colour);
        u32 r = (c & 31) * 255 / 31, g = ((c >> 5) & 31) * 255 / 31, b = ((c >> 10) & 31) * 255 / 31;
        lut[i] = 0xFF000000 | (r << 16) | (g << 8) | b;
    }
    out.resize(set.index.size());
    for (size_t p = 0; p < set.index.size(); p++) out[p] = set.index[p] == 0xFF ? 0 : lut[set.index[p]];
    return out;
}

const u32* heroFrame(const Remote& r)
{
    int gender = (r.flags >> 1) & 1;
    int colour = (r.flags >> 4) & 15;
    if (colour >= CoopLook::kPresetCount) colour = 0;
    int dir = r.dir & 3;
    if ((r.flags & 4) && !gC.assets.bike[gender].empty())
    {
        const std::vector<u32>& bike = spriteFrames(true, gender, colour);
        int f = dir * 3;
        if (r.motion != 0)
        {
            float u = fmodf(r.phase, 32.f);     // pedalling: A, still, B, still
            f += (u < 8.f) ? 1 : (u < 16.f) ? 0 : (u < 24.f) ? 2 : 0;
        }
        return &bike[f * 32 * 32];
    }
    return &spriteFrames(false, gender, colour)[heroFrameIndex(r) * 32 * 32];
}

int heroFrameIndex(const Remote& r)
{
    int dir = r.dir & 3;
    if (r.motion == 0) return dir * 3;
    if (r.motion == 1)
    {
        float u = fmodf(r.phase, 32.f);     // 2 tiles: step A, still, step B, still
        return dir * 3 + ((u < 6.f) ? 1 : (u < 16.f) ? 0 : (u < 22.f) ? 2 : 0);
    }
    float u = fmodf(r.phase, 64.f);         // running: 16 units per pose
    return 12 + dir * 3 + ((u < 16.f) ? 1 : (u < 32.f) ? 0 : (u < 48.f) ? 2 : 0);
}

// ---------------------------------------------------------------------------
// Tiny 3x5 font for the name tag
// ---------------------------------------------------------------------------

// Each glyph: 5 rows of 3 pixels, top row in bits 14..12, left pixel first.
const char* kFontChars = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.!?";
const u16 kFont[] = {
    0x2BED, 0x6BAE, 0x3923, 0x6B6E, 0x79A7, 0x79A4, 0x396B, 0x5BED, 0x7497, 0x126A, 0x5BAD, 0x4927, 0x5FED,
    0x6B6D, 0x2B6A, 0x6BA4, 0x2B51, 0x6BAD, 0x388E, 0x7492, 0x5B6F, 0x5B6A, 0x5BFD, 0x5AAD, 0x5A92, 0x72A7,
    0x7B6F, 0x2C97, 0x62A7, 0x628E, 0x5BC9, 0x798E, 0x39EF, 0x7292, 0x7BEF, 0x7BCE, 0x01C0, 0x0002, 0x2482, 0x6282,
};

void drawGlyph(u32* top, int x, int y, u16 bits, u32 color)
{
    for (int row = 0; row < 5; row++)
        for (int col = 0; col < 3; col++)
        {
            if (!((bits >> (14 - (row * 3 + col))) & 1)) continue;
            int px = x + col, py = y + row;
            if (px >= 0 && px < 256 && py >= 0 && py < 192 && bg0Visible(px, py)) top[py * 256 + px] = color;
        }
}

void drawName(u32* top, int cx, int y, const char* name)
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
    int w = n * 4 - 1;
    int x0 = cx - w / 2;
    // Dark outline first, then the letters, for contrast on any background.
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < n; i++)
        {
            const char* hit = strchr(kFontChars, up[i]);
            if (!hit || up[i] == ' ') continue;
            u16 bits = kFont[hit - kFontChars];
            if (pass == 0)
            {
                for (int oy = -1; oy <= 1; oy++)
                    for (int ox = -1; ox <= 1; ox++)
                        if (ox || oy) drawGlyph(top, x0 + i * 4 + ox, y + oy, bits, 0xFF181818);
            }
            else drawGlyph(top, x0 + i * 4, y, bits, 0xFFFFF8E0);
        }
}

u32 applyBright(u32 c, u16 reg)
{
    int mode = (reg >> 14) & 3, f = reg & 0x1F;
    if (f > 16) f = 16;
    if (!f || (mode != 1 && mode != 2)) return c;
    int r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
    if (mode == 1) { r += (255 - r) * f / 16; g += (255 - g) * f / 16; b += (255 - b) * f / 16; }
    else { r -= r * f / 16; g -= g * f / 16; b -= b * f / 16; }
    return 0xFF000000 | (r << 16) | (g << 8) | b;
}

// ---------------------------------------------------------------------------
// Per-frame update
// ---------------------------------------------------------------------------

void buildDrawList(u32 now)
{
    std::vector<DrawItem> items;
    const Local& L = gC.local;
    // The frame on screen was rendered with the camera of the previous frame.
    const Cam& cam = gC.camPrev.valid ? gC.camPrev : gC.camCur;

    if (gC.assets.ok && L.valid && L.field && cam.valid && !linkRoom(L.zone))
    {
        for (int role = 0; role <= 8; role++)
        {
            Remote& r = gC.remotes[role];
            if (!r.active || !r.havePos) continue;
            if (!sameWorld(L.zone, r.zone)) continue;
            float sx, sy, w;
            if (!project(cam, r.x, r.y, r.z, sx, sy, w)) continue;
            float scale = kBillboardUnits * 96.f * cam.proj[5] / w / 32.f;
            if (gL->fs) { scale *= gL->fs->heroScale; sy += gL->fs->heroDrop * scale; }
            if (scale < 0.25f || scale > 4.f) continue;
            if (sx < -64 || sx > 320 || sy < -64 || sy > 256) continue;
            DrawItem it;
            it.frame = heroFrame(r);
            it.ax = sx; it.ay = sy; it.scale = scale; it.depth = w;
            // Busy (battle, bag, any full-screen menu): the partner stays where
            // they stood, with an ellipsis after the name.
            snprintf(it.name, sizeof(it.name), (r.flags & 1) ? "%s" : "%s ...", r.name);
            it.emote = gC.emotes[role];
            items.push_back(it);
        }
        // This player's own bubble, over the game's own hero (no sprite drawn: the game has it).
        float sx, sy, w;
        const int mine = gC.myRole >= 1 && gC.myRole <= 8 ? gC.emotes[gC.myRole] : 0;
        if (mine && project(cam, L.x / 4096.f, L.y / 4096.f, L.z / 4096.f, sx, sy, w))
        {
            DrawItem it;
            it.frame = nullptr;
            it.ax = sx; it.ay = sy; it.depth = w;
            it.scale = kBillboardUnits * 96.f * cam.proj[5] / w / 32.f;
            if (gL->fs) { it.scale *= gL->fs->heroScale; it.ay += gL->fs->heroDrop * it.scale; }
            it.name[0] = 0;
            it.emote = mine;
            if (it.scale >= 0.25f && it.scale <= 4.f) items.push_back(it);
        }
        std::sort(items.begin(), items.end(), [](const DrawItem& a, const DrawItem& b) { return a.depth > b.depth; });
    }

    std::lock_guard<std::mutex> lk(gDrawMx);
    gDraw.swap(items);
}

// Forgets everything (cart changed or gone).  Takes the draw lock first: the
// draw list points into the sprite buffers that this frees.
void resetAll()
{
    std::lock_guard<std::mutex> lk(gDrawMx);
    gDraw.clear();
    gC = Coop();
    gLook.tex.clear();
    gLook.pal.clear();
    // (gLook.mx is not taken here: resetAll runs on the emulation thread, as LookInput, which
    // closes a panel left open where the new game has no look.)
}

}

// ---------------------------------------------------------------------------
// Public surface
// ---------------------------------------------------------------------------

bool B2Coop::Active()
{
    return gC.active;
}

void B2Coop::FrameUpdate(NDS* nds)
{
    gC.frame++;
    gC.nds = nds;
    NDSCart::CartCommon* cart = nds ? nds->NDSCartSlot.GetCart() : nullptr;
    const char* code = cart ? cart->GetHeader().GameCode : nullptr;
    // Black 2 / White 2 (IRE, IRD) and Black / White (IRB, IRA).
    const bool b2 = code && code[0] == 'I' && code[1] == 'R' && (code[2] == 'E' || code[2] == 'D');
    const bool b1 = code && code[0] == 'I' && code[1] == 'R' && (code[2] == 'B' || code[2] == 'A');
    // HeartGold (IPK) and SoulSilver (IPG), Platinum (CPU).
    const bool hgss = code && code[0] == 'I' && code[1] == 'P' && (code[2] == 'K' || code[2] == 'G');
    const bool pt = code && code[0] == 'C' && code[1] == 'P' && code[2] == 'U';
    // Diamond (ADA) and Pearl (APA).
    const bool dp = code && (code[0] == 'A') && (code[1] == 'D' || code[1] == 'P') && code[2] == 'A';
    if (!b2 && !b1 && !hgss && !pt && !dp)
    {
        if (gC.active) resetAll();
        return;
    }
    gL = dp ? &kDiamond : pt ? &kPlatinum : hgss ? &kHeartGold : b1 ? &kBlack : &kBlack2;

    if (!gC.active || gC.romPtr != cart->GetROM() || gC.layout != gL)
    {
        resetAll();
        gC.layout = gL;
        gC.active = true;
        gC.romPtr = cart->GetROM();
        const char* g = getenv("MELONDS_B2_GHOST");
        if (g && sscanf(g, "%d,%d,%d", &gC.ghostDx, &gC.ghostDz, &gC.ghostFlags) >= 2) gC.ghost = true;
    }
    if (!gC.assets.tried) loadAssets(cart->GetROM(), cart->GetROMLength());

    if (!glbOk(nds, gC.glb) || !sysOk(nds))
    {
        if (gC.scanCooldown) gC.scanCooldown--;
        else { discover(nds); gC.scanCooldown = 120; }
    }

    gTrade.nds = nds;
    if (sysOk(nds)) readLocal(nds);
    else gC.local.valid = false;
    readCamera(nds);
    {
        std::lock_guard<std::mutex> lk(gLook.mx);
        gC.wantSex = gLook.panel.lookSex();
        gC.wantColour = gLook.panel.colour();
        gLook.shown = gC.local.valid ? shownSex() : -1;
    }
    applyLook(nds);

    u32 now = SDL_GetTicks();

    // Debug ghost: a fake partner that mirrors us at a tile offset.
    if (gC.ghost && gC.local.valid)
    {
        Remote& gr = gC.remotes[0];
        if (!gr.active) { gr = Remote(); gr.active = true; snprintf(gr.name, sizeof(gr.name), "fantome"); }
        gr.samples.clear();
        Sample s;
        s.senderMs = now; s.x = gC.local.x + gC.ghostDx * 16 * 4096; s.y = gC.local.y;
        s.z = gC.local.z + gC.ghostDz * 16 * 4096; s.zone = gC.local.zone; s.dir = gC.local.dir;
        s.motion = gC.local.motion; s.flags = (u8)((gC.local.field ? 1 : 0) | (shownSex() << 1) | (gC.local.onBike ? 4 : 0) | (gC.wantColour << 4) | gC.ghostFlags);
        gr.samples.push_back(s);
        gr.offsetMin = -kDelayMs;
        gr.lastRxMs = now;
    }

    for (int role = 0; role <= 8; role++)
    {
        Remote& r = gC.remotes[role];
        if (!r.active) continue;
        if (role != 0 && now - r.lastRxMs > kTimeoutMs)
        {
            say(std::string("Co-op : connexion perdue avec ") + (r.name[0] ? r.name : "ton partenaire"));
            r = Remote();
            continue;
        }
        advanceRemote(r, now);
    }

    buildDrawList(now);

    std::lock_guard<std::mutex> lk(gDrawMx);
    bool engineAOnTop = (nds->PowerControl9 & 0x8000) != 0;
    gDrawBright = engineAOnTop ? nds->GPU.MasterBrightnessA : nds->GPU.MasterBrightnessB;
    const GPU2D& eng = engineAOnTop ? nds->GPU.GPU2D_A : nds->GPU.GPU2D_B;
    gDrawWin.dispcnt = eng.DispCnt;
    memcpy(gDrawWin.w0, eng.Win0Coords, 4);
    memcpy(gDrawWin.w1, eng.Win1Coords, 4);
    memcpy(gDrawWin.cnt, eng.WinCnt, 4);
}

int B2Coop::BuildPacket(u8* out, int max)
{
    const Local& L = gC.local;
    if (!gC.active || !L.valid || max < 24) return 0;
    // Bits 4 to 7: the outfit colour (CoopLook.h); the sex is the one shown.
    u8 flags = (u8)((L.field ? 1 : 0) | (shownSex() << 1) | (L.onBike ? 4 : 0) | ((gC.wantColour & 15) << 4));
    bool changed = L.zone != gC.lastSentZone || L.dir != gC.lastSentDir
        || L.motion != gC.lastSentMotion || flags != gC.lastSentFlags;
    u32 since = gC.frame - gC.lastSendFrame;
    bool due = changed || (L.motion ? since >= 2 : since >= 20);
    // Nobody has answered with a presence frame yet (alone in the room, or a
    // peer on a build without this module): a slow hello every 2 s, so an
    // older peer's receive buffer never fills up with frames it ignores.
    if (SDL_GetTicks() - gC.lastB2RxMs > 5000) due = since >= 120;
    if (!due) return 0;

    gC.lastSendFrame = gC.frame;
    gC.lastSentZone = L.zone; gC.lastSentDir = L.dir; gC.lastSentMotion = L.motion; gC.lastSentFlags = flags;

    out[0] = 1;                                 // payload version
    out[1] = flags;
    wr16(out + 2, L.zone);
    wr32(out + 4, SDL_GetTicks());
    wr32(out + 8, (u32)L.x);
    wr32(out + 12, (u32)L.y);
    wr32(out + 16, (u32)L.z);
    out[20] = L.dir;
    out[21] = L.motion;
    wr16(out + 22, ++gC.seq);
    // The games (CoopTrade's family): a player of another pair of games in the same room is not
    // drawn, their coordinates belong to another world.  Older builds send 24 bytes and take
    // the first 24 of these.
    if (max < 28) return 24;
    wr32(out + 24, gL->family);
    // Generation 4: the warp of our map nearest to us (REJOINDRE), 0xFFFF for none.
    if (max < 30) return 28;
    wr16(out + 28, gC.nearWarp);
    return 30;
}

void B2Coop::OnPacket(int role, const u8* data, int len, const char* name)
{
    if (!gC.active || role < 1 || role > 8 || len < 24 || data[0] != 1) return;
    if (len >= 28 && rd32(data + 24) != gL->family) return;     // another game: not on our map
    Sample s;
    s.flags = data[1];
    s.zone = rd16(data + 2);
    s.senderMs = rd32(data + 4);
    s.x = (s32)rd32(data + 8);
    s.y = (s32)rd32(data + 12);
    s.z = (s32)rd32(data + 16);
    s.dir = data[20];
    s.motion = data[21];
    const u16 nearWarp = len >= 30 ? rd16(data + 28) : 0xFFFF;
    // Untrusted input: reject anything a real game state cannot produce.
    if (s.dir > 3 || s.motion > 3 || s.zone > 4000) return;
    const s32 lim = 0x7FFFFFFF / 2;
    if (s.x < -lim || s.x > lim || s.z < -lim || s.z > lim || s.y < -lim || s.y > lim) return;

    u32 now = SDL_GetTicks();
    gC.lastB2RxMs = now;
    Remote& r = gC.remotes[role];
    if (!r.active)
    {
        r = Remote();
        r.active = true;
        snprintf(r.name, sizeof(r.name), "%s", (name && name[0]) ? name : "Joueur");
        say(std::string("Co-op : ") + r.name + " a rejoint la session");
    }
    else if (name && name[0] && strcmp(r.name, name))
        snprintf(r.name, sizeof(r.name), "%s", name);
    r.lastRxMs = now;
    r.nearWarp = nearWarp <= 64 ? nearWarp : 0xFFFF;

    s32 off = (s32)(now - s.senderMs);
    r.offsets.push_back(off);
    if (r.offsets.size() > 120) r.offsets.pop_front();
    r.offsetMin = *std::min_element(r.offsets.begin(), r.offsets.end());

    // Keep samples ordered by sender time; drop duplicates and stale ones.
    if (!r.samples.empty() && (s32)(s.senderMs - r.samples.back().senderMs) <= 0) return;
    r.samples.push_back(s);
    while (r.samples.size() > 64) r.samples.pop_front();
}

bool B2Coop::ReadNarc(const u8* rom, u32 romLen, const char* path, std::vector<std::pair<const u8*, u32>>& out)
{
    Blob blob;
    std::vector<Blob> files;
    if (!romFindFile(rom, romLen, path, blob) || !narcFiles(blob, files)) return false;
    out.clear();
    for (const Blob& f : files) out.push_back({ f.data, f.len });
    return true;
}

bool B2Coop::TakeMessage(char* out, int max)
{
    if (gC.messages.empty() || max <= 0) return false;
    snprintf(out, max, "%s", gC.messages.front().c_str());
    gC.messages.pop_front();
    return true;
}

void B2Coop::DrawOverlay(u32* top, bool transparentBase)
{
    // Held for the whole draw: the items point into the sprite buffers.
    std::lock_guard<std::mutex> lk(gDrawMx);
    u16 bright = gDrawBright;
    const auto put = [top](int x, int y, u8 r, u8 g, u8 b) {
        top[y * 256 + x] = 0xFF000000u | (u32(r) << 16) | (u32(g) << 8) | u32(b);
    };

    for (const DrawItem& it : gDraw)
    {
        float size = 32.f * it.scale;
        int dw = (int)lroundf(size);
        if (dw < 4) continue;
        int x0 = (int)lroundf(it.ax - size / 2.f);
        int y0 = (int)lroundf(it.ay - size);
        if (!it.frame)
        {
            // The own hero's bubble only: just above the head (the hero is a little shorter
            // than the 32-pixel frame).
            if (it.emote) CoopTrade::Session::drawEmote(256, 192, put, (int)lroundf(it.ax), y0 + (int)lroundf(4.f * it.scale), it.emote);
            continue;
        }

        // Ground shadow, like the game's: a darkened ellipse under the feet.
        float rx = 7.5f * it.scale, ry = 3.f * it.scale;
        float cy = it.ay - 2.f * it.scale;
        for (int py = (int)floorf(cy - ry); py <= (int)ceilf(cy + ry); py++)
        {
            if (py < 0 || py >= 192) continue;
            for (int px = (int)floorf(it.ax - rx); px <= (int)ceilf(it.ax + rx); px++)
            {
                if (px < 0 || px >= 256) continue;
                float ex = (px + 0.5f - it.ax) / rx, ey = (py + 0.5f - cy) / ry;
                if (ex * ex + ey * ey > 1.f || !bg0Visible(px, py)) continue;
                u32& c = top[py * 256 + px];
                if (transparentBase) c = 0xA0000000;    // same darkening: 5/8
                else c = 0xFF000000 | ((c >> 1) & 0x7F7F7F) - ((c >> 3) & 0x1F1F1F);
            }
        }
        for (int dy = 0; dy < dw; dy++)
        {
            int py = y0 + dy;
            if (py < 0 || py >= 192) continue;
            int sy = dy * 32 / dw;
            for (int dx = 0; dx < dw; dx++)
            {
                int px = x0 + dx;
                if (px < 0 || px >= 256) continue;
                u32 c = it.frame[sy * 32 + dx * 32 / dw];
                if (!(c >> 24) || !bg0Visible(px, py)) continue;
                top[py * 256 + px] = applyBright(c, bright) | 0xFF000000;
            }
        }
        if (!(bright & 0x1F) || ((bright >> 14) & 3) == 0)
        {
            drawName(top, (int)lroundf(it.ax), y0 - 7, it.name);
            if (it.emote) CoopTrade::Session::drawEmote(256, 192, put, (int)lroundf(it.ax), y0 - 9, it.emote);
        }
    }

    {
        std::lock_guard<std::mutex> look(gLook.mx);
        gLook.panel.draw(256, 192, put, gLook.shown);
    }
    std::lock_guard<std::mutex> trade(gTrade.mx);
    gTrade.session.draw(256, 192, put);
}

// Twice a second, under gTrade.mx: a Pokémon caught, evolved, hatched, a badge, told to the room.
void newsTick(NDS* nds, DsTrade& game, bool inRoom)
{
    if (!inRoom) { gTrade.news.pause(); return; }
    std::vector<u8> owned;
    std::vector<ModNuzlocke::NewsMon> mons;
    int badges = -1;
    if (!ModNuzlocke::NewsState(nds, owned, mons, badges) || badges < 0)
    {
        // Two seconds of it: the title screen, a save being loaded, start again after.  Less: the
        // game writing the party (a Pokémon joining it), asked again next time.
        if (++gTrade.newsMisses >= 4) gTrade.news.pause();
        return;
    }
    gTrade.newsMisses = 0;
    CoopNews::Sight sight;
    sight.owned.swap(owned);
    for (const ModNuzlocke::NewsMon& m : mons) sight.party.push_back({ m.id, m.species, m.egg, m.shiny });
    sight.badges = badges;
    sight.field = gC.local.valid && gC.local.field;
    gTrade.news.update(gTrade.session, game, sight, CoopTrade::Session::Badge);
}

u32 B2Coop::TradeInput(NDS* nds, u32 mask, bool busy, int myRole)
{
    if (!gC.active) return mask;
    std::lock_guard<std::mutex> lk(gTrade.mx);
    gTrade.nds = nds;
    // The bubbles, for the drawing list (buildDrawList, on this thread too).
    const auto keepEmotes = [myRole] {
        for (int r = 0; r <= 8; r++) gC.emotes[r] = gTrade.session.emoteOf(r);
        gC.myRole = myRole;
    };
    DsTrade game;
    dsBattleTick(nds);
    gTrade.session.setMe(myRole >= 1 && myRole <= 8 ? myRole : -1);
    if (++gTrade.newsFrames >= 30)
    {
        gTrade.newsFrames = 0;
        newsTick(nds, game, myRole >= 1 && myRole <= 8);
    }
    if (busy && !gTrade.session.isOpen()) {
        gTrade.session.elsewhere();   // another panel has the keys: no hint under it
        keepEmotes();
        return mask;
    }
    // DS keys as in LookInput: bits 0 to 9 like CoopRoulette, a bit at 0 is a key held.
    const u32 held = ~mask & 0xFFF;
    const u32 out = gTrade.session.filter(held & 0x3FF, game);
    keepEmotes();
    const u32 extra = gTrade.session.isOpen() ? 0 : (held & 0xC00);
    return (mask & ~0xFFFu) | (~(out | extra) & 0xFFF);
}

bool B2Coop::TradeOpen()
{
    std::lock_guard<std::mutex> lk(gTrade.mx);
    return gTrade.session.isOpen();
}

// Called once a frame by the Soul Link (emulator thread, after B2Coop::FrameUpdate): a battle
// between players and the 3 seconds after it, while the parties are put back.
bool B2Coop::DuelOn()
{
    static int after = 0;
    if (gBattle.phase != DsBattleState::Off)
    {
        after = 180;
        return true;
    }
    if (after > 0)
    {
        after--;
        return true;
    }
    return false;
}

int B2Coop::TradeTake(u8* out, int max)
{
    std::lock_guard<std::mutex> lk(gTrade.mx);
    std::vector<u8> msg;
    if (!gTrade.session.take(msg) || (int)msg.size() > max) return 0;
    memcpy(out, msg.data(), msg.size());
    return (int)msg.size();
}

void B2Coop::TradeReceive(int role, const u8* data, int len)
{
    if (!gC.active || role < 1 || role > 8 || len <= 0) return;
    std::lock_guard<std::mutex> lk(gTrade.mx);
    DsTrade game;
    gTrade.session.receive(role, data, (size_t)len, game);
}

void B2Coop::Configure()
{
    std::lock_guard<std::mutex> lk(gLook.mx);
    gLook.panel.configure();
}

u32 B2Coop::LookInput(u32 mask, bool busy)
{
    // Where the look is not known (Black and White) the panel only opens with something else to
    // show (REJOINDRE, the bubbles): CoopLook::Game::hasLook.
    if (!gC.active) return mask;
    mask = tripKeys(mask);
    if (gC.trip.frames > 0) return mask;          // walking onto the warp: no panel
    std::lock_guard<std::mutex> lk(gLook.mx);
    if (busy && !gLook.panel.isOpen()) return mask;
    // DS keys: bits 0 to 9 are A, B, Select, Start, Right, Left, Up, Down, R, L, as in
    // CoopRoulette; 10 and 11 are X and Y.  A bit at 0 is a key held.
    DsLook game;
    const u32 held = ~mask & 0xFFF;
    const u32 out = gLook.panel.filter(held & 0x3FF, game);
    const u32 extra = gLook.panel.isOpen() ? 0 : (held & 0xC00);
    return (mask & ~0xFFFu) | (~(out | extra) & 0xFFF);
}

bool B2Coop::LookOpen()
{
    std::lock_guard<std::mutex> lk(gLook.mx);
    return gLook.panel.isOpen();
}

void B2Coop::LabLook(int sex, int colour)
{
    std::lock_guard<std::mutex> lk(gLook.mx);
    if (sex >= -1 && sex <= 1) gLook.panel.setLookSex(sex);
    if (colour >= 0) gLook.panel.forceColour(colour);
}

void B2Coop::DebugString(char* out, int max)
{
    const Local& L = gC.local;
    const Cam& c = gC.camCur;
    float sx = 0, sy = 0, w = 0;
    bool pr = c.valid && L.valid && project(c, L.x / 4096.f, L.y / 4096.f, L.z / 4096.f, sx, sy, w);
    size_t items;
    {
        std::lock_guard<std::mutex> lk(gDrawMx);
        items = gDraw.size();
    }
    int remotes = 0;
    for (int i = 0; i <= 8; i++) remotes += gC.remotes[i].active ? 1 : 0;
    float dax = -1, day = -1;
    {
        std::lock_guard<std::mutex> lk(gDrawMx);
        if (!gDraw.empty()) { dax = gDraw[0].ax; day = gDraw[0].ay; }
    }
    const Cam& pc = gC.camPrev;
    std::string look;
    {
        std::lock_guard<std::mutex> lk(gLook.mx);
        look = gLook.panel.debug();
    }
    std::string trade;
    {
        std::lock_guard<std::mutex> lk(gTrade.mx);
        trade = gTrade.session.debug() + " nouvelles_attente=" + std::to_string(gTrade.news.waiting());
        const DsBattleState& b = gBattle;
        char lien[200];
        snprintf(lien, sizeof(lien), " lien(role=%d moteur=%d graine=%d actif=%d bs=%08X menus=%d attente=%d sortie=%d parti=%d phase=%d remplace=%d question=%d)",
                 b.role, b.peerEngine, b.seedKnown ? 1 : 0, (b.lk || b.lk5) ? 1 : 0, b.lk5 ? b.mm : b.bs, b.lk5 ? b.stage5 : b.patched ? 1 : 0,
                 (int)(b.lk5 ? b.in5.size() : b.in.size()), (int)b.out.size(),
                 b.gone ? 1 : 0, (int)b.phase, b.lk5 ? (b.ask5 == 5 || b.ask5 == 6 ? 1 : 0) : b.switchArmed ? 1 : 0, b.ask5);
        trade += lien;
    }
    DsTrade tradeGame;
    int n = snprintf(out, max, "%s libre=%d devant=%d look(sexe=%d couleur=%d images=%u palettes=%u %s) ", trade.c_str(),
                     tradeGame.free() ? 1 : 0, facedPlayer(), gC.local.valid ? shownSex() : -1, gC.wantColour,
                     (unsigned)gLook.tex.size(), (unsigned)gLook.pal.size(), look.c_str());
    if (n < 0 || n >= max) return;
    out += n; max -= n;
    snprintf(out, max,
        "active=%d sprites=%d zones=%u glb=%08X sys=%08X local(valid=%d field=%d zone=%u x=%.1f y=%.1f z=%.1f dir=%u g=%u mot=%u) "
        "cam=%d proj(local)=%d %.1f,%.1f w=%.1f remotes=%d draw=%u ghost=%d camT=%.1f,%.1f,%.1f prevT=%.1f,%.1f,%.1f item=%.1f,%.1f",
        gC.active, gC.assets.ok, (unsigned)gC.assets.zoneMatrix.size(), gC.glb, gC.sysPtr,
        L.valid, L.field, L.zone, L.x / 4096.f, L.y / 4096.f, L.z / 4096.f, L.dir, L.gender, L.motion,
        c.valid, pr, sx, sy, w, remotes, (unsigned)items, gC.ghost, c.cam[9], c.cam[10], c.cam[11], pc.cam[9], pc.cam[10], pc.cam[11], dax, day);
}

// Test lab: each hero's palette and its frame facing down, as palette indices (0xFF clear).
void B2Coop::LabHeroes(const char* dir)
{
    for (int g = 0; g < 2; g++)
    {
        const SpriteSet& set = gC.assets.hero[g];
        if (set.index.size() < 4 * 32 * 32) continue;
        std::string path = std::string(dir) + "/hero" + std::to_string(g) + ".txt";
        FILE* f = fopen(path.c_str(), "wb");
        if (!f) continue;
        for (size_t i = 0; i < set.palette.size() && i < 16; i++) fprintf(f, "%04X ", set.palette[i]);
        fprintf(f, "\n");
        const u8* frame = &set.index[3 * 32 * 32];
        for (int y = 0; y < 32; y++)
        {
            for (int x = 0; x < 32; x++) fprintf(f, "%02X ", frame[y * 32 + x]);
            fprintf(f, "\n");
        }
        fclose(f);
    }
}
