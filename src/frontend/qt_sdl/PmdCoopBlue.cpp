// Pokémon Donjon Mystère : Équipe de Secours Bleue (DS, EU APHP) : co-op.  Voir PmdCoopBlue.h et docs/pmd/bleue.md.
// Légende : VU = vérifié au labo sur la ROM EU ; CODE = lu dans le code ARM de la ROM ; SUPPOSÉ = non vérifié.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <vector>

#include <SDL2/SDL.h>

#include "PmdCoopBlue.h"
#include "NDS.h"
#include "GPU.h"
#include "NDSCart.h"

using namespace melonDS;

namespace
{

// ---------------------------------------------------------------------------
// Adresses (RAM principale, ROM EU APHP).  Statiques : la structure du donjon n'est pas allouée (VU sur 3 étages).
// ---------------------------------------------------------------------------
// Overlay du donjon : chargé seulement dans un donjon.  Ses fonctions sont reconnues par leur premier mot.
const u32 kFnSetPreseed = 0x0219D124;   // SetDungeonRNGPreseed23Bit(r0) : état = (r0|1) & 0xFFFFFF   (CODE + VU)
const u32 kFnSetPreseedW0 = 0xE59F1010; // ldr r1,[pc,#0x10]   (adresse de l'état, mot 0x0219D13C)
const u32 kFnGenSeed = 0x0219D0C4;      // GenerateDungeonRNGSeed : deux pas du LCG x*0x5D588B65+1 sur l'état  (CODE)
const u32 kFnGenSeedW0 = 0xE92D4010;    // push {r4,lr}
const u32 kPreseedState = 0x021B3F5C;   // état de la chaîne de pré-graines (23 bits)                      (VU)
// Structure du donjon.
const u32 kDunId = 0x0212DC18;          // u8 : id du donjon (0 = Petit Bois)                                (VU)
const u32 kDunFloor = 0x0212DC19;       // u8 : étage (1...)                                                 (VU)
const u32 kLeaderPtr = 0x02124C38;      // pointeur de l'entité du héros (table d'équipe, 4 pointeurs)       (VU)
const u32 kEntPix = 0xC, kEntInfo = 0x70, kEntDir = 0x6C;   // s32 x,y << 8 ; *info ; u8 dir (0 bas, 2 droite, 4 haut, 6 gauche) VU
const u32 kInfoSpecies = 2;             // s16 : espèce dans la structure d'info (7 = Carapuce)              (VU)
// Mode sol (base, village).
const u32 kGroundX = 0x021295B4;        // s32 : pixels de la carte du héros ; y en +4 (2 px par image à la marche)  (VU)
const u32 kHeroSpeciesSave = 0x020E47D2;// u16 : espèce du héros dans l'équipe sauvegardée (07 = Carapuce)   (SUPPOSÉ : un seul jeu)

// Où le jeu pose les pieds du héros à l'écran du bas (VU, sol et donjon).
const int kAnchorX = 128, kAnchorY = 108;
const int kMaxSpr = 48;
const u32 kTimeoutMs = 6000;

u32 rd32(const u8* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((u32)p[3] << 24); }
u16 rd16(const u8* p) { return p[0] | (p[1] << 8); }
void wr32(u8* p, u32 v) { p[0] = v & 0xFF; p[1] = (v >> 8) & 0xFF; p[2] = (v >> 16) & 0xFF; p[3] = v >> 24; }
void wr16(u8* p, u16 v) { p[0] = v & 0xFF; p[1] = v >> 8; }
u32 nowMs() { return (u32)SDL_GetTicks(); }

enum Mode { kNone = 0, kGround = 1, kDungeon = 2 };

struct Pos
{
    u8 mode = kNone, dun = 0, floor = 0, dir = 0, moving = 0;
    u16 species = 0;
    s32 x = 0, y = 0;                       // pixels de la carte
};

NDS* gNds = nullptr;

const u8* ram(u32 addr, u32 n)
{
    if (!gNds || addr < 0x02000000 || addr + n > 0x02000000 + 0x400000) return nullptr;
    return gNds->MainRAM + (addr & gNds->MainRAMMask);
}
bool r32(u32 addr, u32& v) { const u8* p = ram(addr, 4); if (!p) return false; v = rd32(p); return true; }
bool r16(u32 addr, u32& v) { const u8* p = ram(addr, 2); if (!p) return false; v = rd16(p); return true; }
bool r8(u32 addr, u32& v) { const u8* p = ram(addr, 1); if (!p) return false; v = *p; return true; }

bool inDungeon()
{
    u32 a = 0, b = 0;
    return r32(kFnSetPreseed, a) && a == kFnSetPreseedW0 && r32(kFnGenSeed, b) && b == kFnGenSeedW0;
}

// ---------------------------------------------------------------------------
// Sprite d'un héros : capture OAM du moteur du bas (VU : dans les deux modes le héros est dessiné par deux objets, son ombre
// 16x8 centrée sur (128,108) +-1 et son corps (16x32 ou 32x32) juste au-dessus).  On envoie la capture (au plus 48x48,
// 15 couleurs) : l'ami est dessiné avec SON espèce sans que l'on connaisse le format des sprites de la ROM.
// ---------------------------------------------------------------------------
struct Sprite
{
    int w = 0, h = 0, ox = 0, oy = 0;           // ox, oy : coin haut gauche par rapport à l'ancre
    u16 pal[16] = {};                           // RGB555, l'indice 0 est transparent
    std::vector<u8> idx;                        // w*h
    std::vector<u32> rgb;                       // w*h RGB32, 0 = transparent
    u32 hash = 0;
    bool empty() const { return w <= 0; }
};

void toRgb(Sprite& s)
{
    s.rgb.assign(s.w * s.h, 0);
    for (int i = 0; i < s.w * s.h; i++)
    {
        if (!s.idx[i]) continue;
        const u16 c = s.pal[s.idx[i]];
        s.rgb[i] = 0xFF000000 | ((u32)((c & 31) * 255 / 31) << 16) | ((u32)(((c >> 5) & 31) * 255 / 31) << 8) | (u32)(((c >> 10) & 31) * 255 / 31);
    }
}

struct Obj { int x, y, w, h, tile, pal; bool hf, vf, c256; };

bool readObj(int i, Obj& o)
{
    static const int SZ[3][4][2] = {
        { {8,8}, {16,16}, {32,32}, {64,64} }, { {16,8}, {32,8}, {32,16}, {64,32} }, { {8,16}, {8,32}, {16,32}, {32,64} } };
    const bool bottomIsA = (gNds->PowerControl9 & 0x8000) == 0;
    const u16* a = (const u16*)(gNds->GPU.OAM + (bottomIsA ? 0 : 0x400) + i * 8);
    if ((a[0] & 0x300) == 0x200 || (a[0] & 0x300) == 0x300) return false;           // masqué ou rotation (non géré)
    const int shape = a[0] >> 14, size = a[1] >> 14;
    if (shape > 2) return false;
    o.w = SZ[shape][size][0]; o.h = SZ[shape][size][1];
    o.y = a[0] & 0xFF; o.x = a[1] & 0x1FF; if (o.x >= 256) o.x -= 512; if (o.y >= 192) o.y -= 256;
    o.hf = (a[1] >> 12) & 1; o.vf = (a[1] >> 13) & 1; o.tile = a[2] & 0x3FF; o.pal = a[2] >> 12; o.c256 = (a[0] & 0x2000) != 0;
    return true;
}

// RGB555 d'un pixel d'objet (0xFFFF = transparent).
u16 objPixel(const Obj& o, int px, int py)
{
    const GPU2D& g = (gNds->PowerControl9 & 0x8000) ? gNds->GPU.GPU2D_B : gNds->GPU.GPU2D_A;
    const bool bottomIsA = (gNds->PowerControl9 & 0x8000) == 0;
    if (o.hf) px = o.w - 1 - px;
    if (o.vf) py = o.h - 1 - py;
    const int tx = px >> 3, ty = py >> 3, tw = o.w >> 3;
    const u32 boundary = (g.DispCnt >> 20) & 3;
    u32 tileIdx;
    if (g.DispCnt & 0x10) tileIdx = (o.tile << boundary) + (u32)(ty * tw + tx) * (o.c256 ? 2 : 1);
    else tileIdx = o.tile + ty * 32 + tx * (o.c256 ? 2 : 1);
    const u32 addr = tileIdx * 32 + (py & 7) * (o.c256 ? 8 : 4) + (px & 7) / (o.c256 ? 1 : 2);
    const u8 v = bottomIsA ? gNds->GPU.ReadVRAM_AOBJ<u8>(addr) : gNds->GPU.ReadVRAM_BOBJ<u8>(addr);
    int ci;
    if (o.c256) ci = v; else { ci = (px & 1) ? (v >> 4) : (v & 15); if (ci) ci += o.pal * 16; }
    if (!(o.c256 ? v : (ci & 15))) return 0xFFFF;
    const u8* pal = gNds->GPU.Palette + (bottomIsA ? 0x200 : 0x600);
    return rd16(pal + ci * 2) & 0x7FFF;
}

bool captureHero(Sprite& out)
{
    Obj shadow = {}, body = {};
    bool gotS = false, gotB = false;
    for (int i = 127; i >= 0 && !gotS; i--)                              // l'ombre : 16x8 qui couvre l'ancre
    {
        Obj o;
        if (readObj(i, o) && o.w == 16 && o.h == 8 && kAnchorX >= o.x && kAnchorX < o.x + o.w && kAnchorY >= o.y && kAnchorY < o.y + o.h)
        { shadow = o; gotS = true; }
    }
    if (!gotS) return false;
    const int bx = shadow.x + 8, by = shadow.y - 4;                      // juste au-dessus du centre de l'ombre
    for (int i = 127; i >= 0 && !gotB; i--)
    {
        Obj o;
        if (!readObj(i, o) || (o.w == 16 && o.h == 8)) continue;
        if (bx >= o.x && bx < o.x + o.w && by >= o.y && by < o.y + o.h) { body = o; gotB = true; }
    }
    const Obj parts[2] = { shadow, body };
    const int n = gotB ? 2 : 1;
    int x0 = 999, y0 = 999, x1 = -999, y1 = -999;
    for (int k = 0; k < n; k++)
    { x0 = std::min(x0, parts[k].x); y0 = std::min(y0, parts[k].y); x1 = std::max(x1, parts[k].x + parts[k].w); y1 = std::max(y1, parts[k].y + parts[k].h); }
    if (x1 - x0 > kMaxSpr || y1 - y0 > kMaxSpr) return false;
    const int w = x1 - x0, h = y1 - y0;
    std::vector<u16> px(w * h, 0xFFFF);
    for (int k = n - 1; k >= 0; k--)                                      // le corps d'abord ; l'ombre ne prend que le vide
        for (int y = 0; y < parts[k].h; y++)
            for (int x = 0; x < parts[k].w; x++)
            {
                const u16 c = objPixel(parts[k], x, y);
                u16& d = px[(parts[k].y + y - y0) * w + parts[k].x + x - x0];
                if (c != 0xFFFF && d == 0xFFFF) d = c;
            }
    std::vector<std::pair<int, u16>> freq;                                // 15 couleurs au plus
    for (u16 c : px)
    {
        if (c == 0xFFFF) continue;
        bool f = false;
        for (auto& e : freq) if (e.second == c) { e.first++; f = true; break; }
        if (!f) freq.push_back({1, c});
    }
    std::sort(freq.begin(), freq.end(), [](const std::pair<int, u16>& a, const std::pair<int, u16>& b) { return a.first > b.first; });
    const int nc = (int)std::min<size_t>(15, freq.size());
    out = Sprite();
    out.w = w; out.h = h; out.ox = x0 - kAnchorX; out.oy = y0 - kAnchorY;
    for (int i = 0; i < nc; i++) out.pal[i + 1] = freq[i].second;
    out.idx.assign(w * h, 0);
    u32 hash = 2166136261u;
    for (int i = 0; i < w * h; i++)
    {
        if (px[i] == 0xFFFF) continue;
        int best = 1, bd = 1 << 30;
        for (int k = 1; k <= nc; k++)
        {
            const int dr = (px[i] & 31) - (out.pal[k] & 31), dg = ((px[i] >> 5) & 31) - ((out.pal[k] >> 5) & 31), db = ((px[i] >> 10) & 31) - ((out.pal[k] >> 10) & 31);
            const int d = dr * dr + dg * dg + db * db;
            if (d < bd) { bd = d; best = k; }
        }
        out.idx[i] = (u8)best;
        hash = (hash ^ (u32)best) * 16777619u;
    }
    out.hash = hash ^ (u32)(w * 64 + h);
    toRgb(out);
    return true;
}

struct Remote
{
    bool active = false, ghost = false;
    char name[24] = {};
    Pos p;
    Sprite spr;
    u32 lastRxMs = 0;
    float dx = 0, dy = 0;
    bool placed = false;
    int ghostDx = 0, ghostDy = 0;
};

struct DrawItem { int sx, sy; std::shared_ptr<Sprite> spr; char name[24]; };
std::mutex gDrawMx;
std::vector<DrawItem> gDraw;
int gDbgDraw = 0, gDbgFree = 1;

struct State
{
    bool active = false;
    int myRole = 0, peers = 0;
    u32 hostSeed = 0, labSeed = 0;
    u32 frame = 0;
    Pos me;
    bool patched = false;
    u32 dbgSeed = 0;
    Remote remotes[9];
    Sprite mySpr;
    u32 sentHash = 0, sentMs = 0;
};
State gS;

// SetDungeonRNGPreseed23Bit d'origine (VU) :
//   124 ldr r1,[pc,#0x10] ; 128 orr r0,r0,#1 ; 12C str r0,[r1] ; 130 bic r0,r0,#0xFF000000 ; 134 str r0,[r1] ; 138 bx lr
// Remplacée par :
//   124 ldr r1,[pc,#0x10] ; 128 ldr r0,[pc,#4] (-> 134) ; 12C str r0,[r1] ; 130 bx lr ; 134 .word graine
// La graine de l'hôte est posée au lieu de celle que RunDungeon vient de tirer.  Les mots 0x138 et 0x13C ne bougent pas.
void updatePatch()
{
    if (!inDungeon()) { gS.patched = false; return; }
    const u32 seed = gS.labSeed ? gS.labSeed : gS.hostSeed;
    const bool want = seed != 0 && (gS.labSeed || gS.peers > 0);
    u32 w128 = 0, w12c = 0, w130 = 0, w134 = 0;
    r32(kFnSetPreseed + 4, w128); r32(kFnSetPreseed + 8, w12c); r32(kFnSetPreseed + 12, w130); r32(kFnSetPreseed + 16, w134);
    const bool isOrig = (w128 == 0xE3800001 && w12c == 0xE5810000 && w130 == 0xE3C004FF && w134 == 0xE5810000);
    const bool isStub = (w128 == 0xE59F0004 && w12c == 0xE5810000 && w130 == 0xE12FFF1E);
    if (!isOrig && !isStub) return;         // autre version du jeu : on n'y touche pas
    const u32 val = (seed & 0xFFFFFF) | 1;
    if (want)
    {
        if (isOrig || w134 != val)
        {
            gNds->ARM9Write32(kFnSetPreseed + 4, 0xE59F0004);
            gNds->ARM9Write32(kFnSetPreseed + 8, 0xE5810000);
            gNds->ARM9Write32(kFnSetPreseed + 12, 0xE12FFF1E);
            gNds->ARM9Write32(kFnSetPreseed + 16, val);
        }
        gS.patched = true;
    }
    else if (isStub)
    {
        gNds->ARM9Write32(kFnSetPreseed + 4, 0xE3800001);
        gNds->ARM9Write32(kFnSetPreseed + 8, 0xE5810000);
        gNds->ARM9Write32(kFnSetPreseed + 12, 0xE3C004FF);
        gNds->ARM9Write32(kFnSetPreseed + 16, 0xE5810000);
        gS.patched = false;
    }
}

void readLocal()
{
    Pos p;
    if (inDungeon())
    {
        u32 ent = 0, info = 0, id = 0, fl = 0, t = 0;
        if (r32(kLeaderPtr, ent) && ent >= 0x02000000 && ent < 0x02400000 && r32(ent, t) && t == 1)
        {
            u32 px = 0, py = 0, d = 0, sp = 0;
            r32(ent + kEntPix, px); r32(ent + kEntPix + 4, py); r8(ent + kEntDir, d);
            if (r32(ent + kEntInfo, info) && info >= 0x02000000 && info < 0x02400000) r16(info + kInfoSpecies, sp);
            r8(kDunId, id); r8(kDunFloor, fl);
            p.mode = kDungeon; p.x = (s32)px >> 8; p.y = (s32)py >> 8; p.dir = (u8)((d >> 1) & 3); p.species = (u16)sp;
            p.dun = (u8)id; p.floor = (u8)fl;
        }
    }
    else
    {
        u32 x = 0, y = 0, sp = 0;
        if (r32(kGroundX, x) && r32(kGroundX + 4, y) && (s32)x > 0 && (s32)x < 4096 && (s32)y > 0 && (s32)y < 4096)
        {
            r16(kHeroSpeciesSave, sp);
            p.mode = kGround; p.x = (s32)x; p.y = (s32)y; p.species = (u16)sp;
        }
    }
    // direction au sol et "marche" : déduits du déplacement (la variable de direction du sol n'est pas trouvée)
    static Pos last; static u32 lastFrame = 0;
    if (p.mode == last.mode && p.mode != kNone)
    {
        const s32 dx = p.x - last.x, dy = p.y - last.y;
        p.moving = (dx || dy) ? 1 : (gS.frame - lastFrame < 6 ? gS.me.moving : 0);
        if (p.mode == kGround) p.dir = (dx || dy) ? (u8)((std::abs(dx) > std::abs(dy)) ? (dx > 0 ? 1 : 3) : (dy > 0 ? 0 : 2)) : gS.me.dir;
        if (dx || dy) lastFrame = gS.frame;
    }
    last = p;
    gS.me = p;
}

void buildDrawList()
{
    std::vector<DrawItem> list;
    if (gS.me.mode != kNone)
        for (int r = 0; r <= 8; r++)
        {
            const Remote& R = gS.remotes[r];
            if (!R.active || R.spr.empty() || R.p.mode != gS.me.mode) continue;
            if (gS.me.mode == kDungeon && (R.p.dun != gS.me.dun || R.p.floor != gS.me.floor)) continue;
            // Sol : l'id de la carte n'est pas trouvé (SUPPOSÉ) : deux joueurs dans deux endroits différents de la base ou du
            // village se verraient si leurs pixels coïncident.
            DrawItem it;
            it.sx = kAnchorX + (int)(R.dx - gS.me.x);
            it.sy = kAnchorY + (int)(R.dy - gS.me.y);
            it.spr = std::make_shared<Sprite>(R.spr);
            snprintf(it.name, sizeof(it.name), "%s", R.name);
            list.push_back(it);
        }
    std::lock_guard<std::mutex> lk(gDrawMx);
    gDraw.swap(list);
}

void tickRemotes()
{
    const u32 t = nowMs();
    for (int r = 0; r <= 8; r++)
    {
        Remote& R = gS.remotes[r];
        if (!R.active) continue;
        if (R.ghost)
        {
            R.spr = gS.mySpr;
            R.p.mode = gS.me.mode; R.p.dun = gS.me.dun; R.p.floor = gS.me.floor;
            R.p.x = gS.me.x + R.ghostDx; R.p.y = gS.me.y + R.ghostDy;
            R.dx = (float)R.p.x; R.dy = (float)R.p.y;
            continue;
        }
        if (t - R.lastRxMs > kTimeoutMs) { R = Remote(); continue; }
        if (!R.placed) { R.dx = (float)R.p.x; R.dy = (float)R.p.y; R.placed = true; }
        const float ex = R.p.x - R.dx, ey = R.p.y - R.dy;
        if (fabsf(ex) > 200 || fabsf(ey) > 200) { R.dx = (float)R.p.x; R.dy = (float)R.p.y; }
        else { R.dx += ex * 0.35f; R.dy += ey * 0.35f; }
    }
}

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

bool PmdCoopBlue::Active() { return gS.active; }
void PmdCoopBlue::SetRoom(int myRole, int peers) { gS.myRole = myRole; gS.peers = peers; }
void PmdCoopBlue::LabSeed(u32 seed) { gS.labSeed = seed; }
bool PmdCoopBlue::TakeMessage(char*, int) { return false; }

void PmdCoopBlue::LabGhost(int dx, int dy)
{
    Remote& R = gS.remotes[0];
    R = Remote();
    if (!dx && !dy) return;
    R.active = true; R.ghost = true; R.ghostDx = dx; R.ghostDy = dy;
    snprintf(R.name, sizeof(R.name), "FANTOME");
}

void PmdCoopBlue::FrameUpdate(NDS* nds)
{
    gS.frame++;
    gNds = nds;
    NDSCart::CartCommon* cart = nds ? nds->NDSCartSlot.GetCart() : nullptr;
    const char* code = cart ? cart->GetHeader().GameCode : nullptr;
    if (!code || strncmp(code, "APHP", 4))
    {
        if (gS.active) { std::lock_guard<std::mutex> lk(gDrawMx); gDraw.clear(); }
        gS = State();
        return;
    }
    gS.active = true;
    readLocal();
    // L'hôte tire une graine neuve chaque fois qu'il revient hors donjon, la garde dans un donjon.
    static Mode prev = kNone;
    if (gS.myRole == 1 && gS.peers > 0)
    {
        if (!gS.hostSeed || (prev == kDungeon && gS.me.mode == kGround))
        {
            static std::mt19937 rng{ std::random_device{}() };
            gS.hostSeed = (rng() & 0xFFFFFF) | 1;
        }
    }
    else if (gS.peers == 0 && !gS.labSeed) gS.hostSeed = 0;
    if (gS.me.mode != kNone) prev = (Mode)gS.me.mode;
    updatePatch();
    if (gS.me.mode == kDungeon) r32(kPreseedState, gS.dbgSeed);
    if (gS.me.mode != kNone) { Sprite s; if (captureHero(s)) gS.mySpr = std::move(s); }
    tickRemotes();
    buildDrawList();
}

int PmdCoopBlue::BuildPacket(u8* out, int max)
{
    if (!gS.active || max < 600) return 0;                              // même hors carte : la graine de l'hôte doit partir avant le donjon
    const u32 t = nowMs();
    const bool newSpr = !gS.mySpr.empty() && gS.mySpr.hash != gS.sentHash;
    const bool refresh = t - gS.sentMs > 1500;
    if (t - gS.sentMs < 30 && !newSpr) return 0;                       // ~30 paquets par seconde au plus
    int n = 0;
    out[n++] = 1;                                                       // version
    out[n++] = gS.me.mode; out[n++] = gS.me.dun; out[n++] = gS.me.floor; out[n++] = gS.me.dir; out[n++] = gS.me.moving;
    wr16(out + n, gS.me.species); n += 2;
    wr32(out + n, (u32)gS.me.x); n += 4;
    wr32(out + n, (u32)gS.me.y); n += 4;
    wr32(out + n, gS.myRole == 1 ? gS.hostSeed : 0); n += 4;            // seule la graine de l'hôte fait foi
    const bool withSpr = !gS.mySpr.empty() && (newSpr || refresh);
    out[n++] = withSpr ? 1 : 0;
    if (withSpr)
    {
        const Sprite& s = gS.mySpr;
        out[n++] = (u8)s.w; out[n++] = (u8)s.h; out[n++] = (u8)(s8)s.ox; out[n++] = (u8)(s8)s.oy;
        for (int i = 0; i < 16; i++) { wr16(out + n, s.pal[i]); n += 2; }
        for (int i = 0; i < s.w * s.h; i += 2) out[n++] = (u8)(s.idx[i] | ((i + 1 < s.w * s.h ? s.idx[i + 1] : 0) << 4));
        gS.sentHash = s.hash;
    }
    gS.sentMs = t;
    return n;
}

void PmdCoopBlue::OnPacket(int role, const u8* d, int len, const char* name)
{
    if (!gS.active || role < 0 || role > 8 || len < 21 || d[0] != 1) return;
    Remote& R = gS.remotes[role];
    R.active = true; R.ghost = false;
    snprintf(R.name, sizeof(R.name), "%s", name ? name : "");
    R.p.mode = d[1]; R.p.dun = d[2]; R.p.floor = d[3]; R.p.dir = d[4]; R.p.moving = d[5];
    R.p.species = rd16(d + 6); R.p.x = (s32)rd32(d + 8); R.p.y = (s32)rd32(d + 12);
    const u32 hs = rd32(d + 16);
    if (role == 1 && hs) gS.hostSeed = hs;                              // la graine de l'hôte, valable pour tous
    R.lastRxMs = nowMs();
    if (d[20])
    {
        int n = 21;
        if (len < n + 4 + 32) return;
        Sprite s;
        s.w = d[n]; s.h = d[n + 1]; s.ox = (s8)d[n + 2]; s.oy = (s8)d[n + 3]; n += 4;
        if (s.w <= 0 || s.h <= 0 || s.w > kMaxSpr || s.h > kMaxSpr) return;
        for (int i = 0; i < 16; i++) { s.pal[i] = rd16(d + n); n += 2; }
        if (len < n + (s.w * s.h + 1) / 2) return;
        s.idx.assign(s.w * s.h, 0);
        for (int i = 0; i < s.w * s.h; i++) s.idx[i] = (i & 1) ? (d[n + i / 2] >> 4) : (d[n + i / 2] & 15);
        toRgb(s);
        R.spr = std::move(s);
    }
}

void PmdCoopBlue::Draw(u32* top, u32* bottom)
{
    (void)top;
    if (!gS.active || !bottom) return;
    // Seulement en déplacement libre : ni menu ni dialogue en bas.  Leurs cadres sont d'un bleu fixe (97,130,251) (VU, sol et
    // donjon) ; on les compte entre les lignes 30 et 170 (sous elles, les boutons tactiles du donjon ont le même bleu).
    // Avec le rendu OpenGL les tampons sont vides : on ne peut rien dire, les autres restent affichés.
    int panel = 0;
    bool seen = false;
    for (int y = 30; y < 170; y += 2)
        for (int x = 0; x < 256; x += 2)
        {
            const u32 c = bottom[y * 256 + x];
            seen |= (c & 0xFFFFFF) != 0;
            const int r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255;
            if (abs(r - 97) <= 14 && abs(g - 130) <= 14 && b >= 243) panel++;
        }
    const bool free = !seen || panel < 60;
    std::lock_guard<std::mutex> lk(gDrawMx);
    gDbgDraw = (int)gDraw.size();
    gDbgFree = free ? 1 : 0;
    if (!free) return;
    for (const DrawItem& it : gDraw)
    {
        const Sprite& s = *it.spr;
        for (int y = 0; y < s.h; y++)
            for (int x = 0; x < s.w; x++)
            {
                const u32 c = s.rgb[y * s.w + x];
                const int px = it.sx + s.ox + x, py = it.sy + s.oy + y;
                if (c && px >= 0 && px < 256 && py >= 0 && py < 192) bottom[py * 256 + px] = c;
            }
        nameTag(bottom, it.sx, it.sy + s.oy - 7, it.name);
    }
}

void PmdCoopBlue::DebugString(char* out, int max)
{
    snprintf(out, max, "pmd act=%d mode=%d dun=%d etage=%d x=%d y=%d dir=%d esp=%d marche=%d role=%d peers=%d seed(host=%X lab=%X patche=%d etat=%X) draws=%d libre=%d",
             gS.active ? 1 : 0, gS.me.mode, gS.me.dun, gS.me.floor, gS.me.x, gS.me.y, gS.me.dir, gS.me.species, gS.me.moving,
             gS.myRole, gS.peers, gS.hostSeed, gS.labSeed, gS.patched ? 1 : 0, gS.dbgSeed, gDbgDraw, gDbgFree);
}
