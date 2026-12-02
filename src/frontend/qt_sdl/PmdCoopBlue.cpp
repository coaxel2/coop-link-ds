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
const u32 kWildPtrs = 0x02124C48;       // 16 pointeurs des autres Pokémon (juste après l'équipe, comme pmd-red)  (SUPPOSÉ)
const u32 kTilePtrs = 0x0211FF84;       // 56 x 32 pointeurs de cases ; la case garde son Pokémon en +0xC (DS)    (VU / pmd-red)
// Entity : visible +0x20, spawnGenID +0x26 ; EntityInfo : non-équipe +6, chef +7, PV +0xE, expérience +0x18 (pmd-red).
const u32 kEntVisible = 0x20, kEntGenId = 0x26, kInfoNotTeam = 6, kInfoLeader = 7, kInfoHp = 0xE, kInfoExp = 0x18, kTileMonster = 0xC;
// Experience waiting for the game's end of action pass (AddExpPoints at 0x02183F78 only adds there; the pass then adds
// it to the total and runs LevelUp, with its messages, stats and moves), and the Dungeon byte (+0xD) that asks for it.
const u32 kDungeonPtr = 0x020E0788, kDunExpFlag = 0xD, kInfoLevel = 9, kInfoExpPending = 0x1C8;
const int kMaxFoes = 16, kMaxDead = 48;
const u32 kEntPix = 0xC, kEntInfo = 0x70, kEntDir = 0x6C;   // s32 x,y << 8 ; *info ; u8 dir (0 bas, 2 droite, 4 haut, 6 gauche) VU
const u32 kInfoSpecies = 2;             // s16 : espèce dans la structure d'info (7 = Carapuce)              (VU)
// Mode sol (base, village).
const u32 kGroundX = 0x021295B4;        // s32 : DÉFILEMENT de la carte (pas la position du héros) ; y en +4  (VU ; comme Rouge : sur la Place
                                        // Pokémon le défilement est bloqué et le héros marche sur l'écran)
// Liste des acteurs du sol (gGroundLives, comme pmd-red ground_lives.c) : pointeur en 0x0210EB7C (VU), entrées de 0x1F0 octets :
// id s16 +0, genre s16 +2 (-1 = libre ; héros 1 à 3 ; partenaire suiveur 6 à 9), espèce s16 +8, coins de la boîte de collision
// (s32 << 8) +0x144 et +0x14C ; le centre de la boîte est la position MONDE.  Le héros est l'entrée 0, le partenaire l'entrée 1 ou 2.
const u32 kGroundLives = 0x0210EB7C;
const u32 kLiveSize = 0x1F0, kLiveKind = 2, kLiveSpecies = 8, kLiveBox0 = 0x144, kLiveBox1 = 0x14C;
const int kLiveCount = 0x18;
const int kLiveScriptedMate = 34;   // genre du partenaire PNJ scripté de la cour de la base (VU, Bulbizarre, entrée 3)
// Ancre du sprite (les pieds, 128,108 quand le défilement suit le héros) par rapport au centre de la boîte, moins le défilement.
const int kGAnchorDx = -1, kGAnchorDy = 0;
const u32 kGroundMap = 0x02129580;      // u16 : carte du sol, en tête de la structure qui garde la position du héros (x en +0x34)
                                        // VU : 0x3E dans la base, 0xC0 au bout du Petit Bois (mêmes valeurs que Rouge)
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
    u8 mate = 0;                            // le partenaire (donjon, ou au sol quand il suit le héros) : mêmes unités
    s32 mx = 0, my = 0;
    s32 cx = 0, cy = 0;                     // au sol, local : le défilement de la carte (non envoyé)
};

// Un ennemi de l'étage : indice d'apparition, espèce, PV ; pour un ennemi tombé, l'expérience qu'il a donnée.
struct Foe { u16 gen = 0, species = 0; s16 hp = 0; u16 exp = 0; };
struct LocalFoe { Foe f; u32 ent = 0, info = 0; s32 x = 0, y = 0; u32 stillSince = 0; bool gone = false; };
struct Pending { Foe f; u32 frame = 0; bool hasExp = false; };

NDS* gNds = nullptr;

const u8* ram(u32 addr, u32 n)
{
    if (!gNds || addr < 0x02000000 || addr + n > 0x02000000 + 0x400000) return nullptr;
    return gNds->MainRAM + (addr & gNds->MainRAMMask);
}
bool r32(u32 addr, u32& v) { const u8* p = ram(addr, 4); if (!p) return false; v = rd32(p); return true; }
bool r16(u32 addr, u32& v) { const u8* p = ram(addr, 2); if (!p) return false; v = rd16(p); return true; }
bool r8(u32 addr, u32& v) { const u8* p = ram(addr, 1); if (!p) return false; v = *p; return true; }

// Centre de la boîte de collision d'un acteur du sol, en pixels du monde.
bool liveCentre(u32 a, s32& x, s32& y)
{
    u32 b[4];
    if (!r32(a + kLiveBox0, b[0]) || !r32(a + kLiveBox0 + 4, b[1]) || !r32(a + kLiveBox1, b[2]) || !r32(a + kLiveBox1 + 4, b[3])) return false;
    x = (s32)(((s64)(s32)b[0] + (s32)b[2]) >> 9);
    y = (s32)(((s64)(s32)b[1] + (s32)b[3]) >> 9);
    return x > -4096 && x < 4096 && y > -4096 && y < 4096 && (s32)b[2] >= (s32)b[0] && (s32)b[3] >= (s32)b[1];
}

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

bool captureHero(Sprite& out, int ancX = kAnchorX, int ancY = kAnchorY)
{
    Obj shadow = {}, body = {};
    bool gotS = false, gotB = false;
    for (int i = 127; i >= 0 && !gotS; i--)                              // l'ombre : 16x8 qui couvre l'ancre
    {
        Obj o;
        if (readObj(i, o) && o.w == 16 && o.h == 8 && ancX >= o.x && ancX < o.x + o.w && ancY >= o.y && ancY < o.y + o.h)
        { shadow = o; gotS = true; }
    }
    if (!gotS) return false;
    const int bx = shadow.x + 8, by = shadow.y - 4;                      // juste au-dessus du centre de l'ombre
    // Le corps : parmi les objets qui couvrent ce point (celui du partenaire peut le couvrir aussi quand ils sont côte à côte, VU sur
    // la Place Pokémon), celui dont le bas est le plus près de celui du corps du même acteur (ombre.y + 13, VU) et le centre le plus près de celui de l'ombre
    // (les corps de deux acteurs côte à côte ont le même bas : l'ordre des objets change d'une image à l'autre).
    int bestD = 1 << 30;
    for (int i = 127; i >= 0; i--)
    {
        Obj o;
        if (!readObj(i, o) || (o.w == 16 && o.h == 8)) continue;
        if (bx >= o.x && bx < o.x + o.w && by >= o.y && by < o.y + o.h)
        {
            const int d = std::abs((o.y + o.h) - (shadow.y + 13)) + std::abs((o.x + o.w / 2) - bx);
            if (d < bestD) { bestD = d; body = o; gotB = true; }
        }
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
    out.w = w; out.h = h; out.ox = x0 - ancX; out.oy = y0 - ancY;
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
    Sprite spr, mateSpr;
    u32 lastRxMs = 0;
    float dx = 0, dy = 0, mdx = 0, mdy = 0;
    bool placed = false, matePlaced = false;
    int ghostDx = 0, ghostDy = 0;
    std::vector<Foe> foes, dead;
};

struct DrawItem { int sx, sy; std::shared_ptr<Sprite> spr; char name[24]; };
std::mutex gDrawMx;
std::vector<DrawItem> gDraw;
int gDbgDraw = 0, gDbgFree = 1;
bool wasAnyIn = false;                   // quelqu'un (nous ou un ami) était dans un donjon à l'image précédente (graine de l'hôte)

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
    Sprite mySpr, myMateSpr;
    u32 sentHash = 0, sentMateHash = 0, sentMs = 0, sprMs = 0, mateMs = 0;
    // Ennemis partagés : l'étage suivi, ses ennemis, ceux tombés ici, ceux qui attendent l'expérience du K.O.
    int foeScene = -1;
    std::vector<LocalFoe> foes;
    std::vector<Foe> dead;
    std::vector<Pending> pending;
    u32 leaderInfo = 0, leaderExp = 0;
    u32 sharedKos = 0, sharedExp = 0, hpSyncs = 0;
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
            // Le partenaire : le premier autre membre de l'équipe sur l'étage.
            for (int k = 0; k < 4; k++)
            {
                u32 pe = 0, pt = 0, pi = 0, nt = 1, mx = 0, my = 0;
                if (!r32(kLeaderPtr + 4 * k, pe) || pe == ent || pe < 0x02000000 || pe >= 0x02400000) continue;
                if (!r32(pe, pt) || pt != 1 || !r32(pe + kEntInfo, pi) || pi < 0x02000000 || pi >= 0x02400000 || !r8(pi + kInfoNotTeam, nt) || nt) continue;
                r32(pe + kEntPix, mx); r32(pe + kEntPix + 4, my);
                p.mate = 1; p.mx = (s32)mx >> 8; p.my = (s32)my >> 8;
                break;
            }
        }
    }
    else
    {
        u32 cxu = 0, cyu = 0, sp = 0, map = 0, lives = 0;
        r32(kGroundX, cxu); r32(kGroundX + 4, cyu); r16(kGroundMap, map); r16(kHeroSpeciesSave, sp);
        const s32 cx = (s32)cxu, cy = (s32)cyu;
        s32 hx = 0, hy = 0;
        bool haveHero = false;
        if (r32(kGroundLives, lives) && lives >= 0x02000000 && lives + kLiveSize * kLiveCount < 0x02400000)
        {
            u32 id = 0, kind = 0, spc = 0;
            if (liveCentre(lives, hx, hy) && r16(lives, id) && id == 0 && r16(lives + kLiveKind, kind) && (s16)kind >= 1 && (s16)kind <= 3 &&
                r16(lives + kLiveSpecies, spc) && spc)
            {
                haveHero = true;
                for (int k = 1; k <= 2; k++)
                {
                    const u32 a = lives + kLiveSize * k;
                    u32 pid = 0, pk = 0, ps = 0;
                    s32 px = 0, py = 0;
                    if (r16(a, pid) && (int)pid == k && r16(a + kLiveKind, pk) && (s16)pk >= 6 && (s16)pk <= 9 && r16(a + kLiveSpecies, ps) && ps &&
                        liveCentre(a, px, py))
                    { p.mate = 1; p.mx = px; p.my = py; break; }
                }
                // Cour de la base (jour 2) : le partenaire est un PNJ scripté (genre 34, entrée 3, VU), pas l'entrée 1 ou 2.
                for (int k = 3; k < kLiveCount && !p.mate; k++)
                {
                    const u32 a = lives + kLiveSize * k;
                    u32 pid = 0, pk = 0, ps = 0;
                    s32 px = 0, py = 0;
                    if (r16(a, pid) && (int)pid == k && r16(a + kLiveKind, pk) && (s16)pk == kLiveScriptedMate && r16(a + kLiveSpecies, ps) && ps &&
                        ps != spc && liveCentre(a, px, py))
                    { p.mate = 1; p.mx = px; p.my = py; }
                }
            }
        }
        if (!haveHero && cx > 0 && cx < 4096 && cy > 0 && cy < 4096) { hx = cx + 129; hy = cy + 108; haveHero = true; }   // sans la liste : héros au milieu
        if (haveHero)
        {
            p.mode = kGround; p.x = hx; p.y = hy; p.species = (u16)sp; p.cx = cx; p.cy = cy;
            p.dun = (u8)(map & 0xFF); p.floor = (u8)(map >> 8);         // au sol : la carte, dans les octets du donjon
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

// ---------------------------------------------------------------------------
// Ennemis partagés.  Sur le même plan, les premiers ennemis sont les mêmes, avec le même spawnGenID.  Chaque jeu garde
// ses tours ; seul l'état des ennemis voyage : un K.O. chez l'un retire l'ennemi chez les autres (avec l'expérience que
// le K.O. a donnée, pour chaque équipe), un coup baisse ses PV partout (les plus bas gagnent).
// ---------------------------------------------------------------------------
bool validPtr(u32 a) { return a >= 0x02000000 && a < 0x02400000; }

bool inDead(const Foe& f)
{
    for (const Foe& d : gS.dead) if (d.gen == f.gen && d.species == f.species) return true;
    return false;
}

void addDead(const Foe& f)
{
    if (inDead(f)) return;
    if ((int)gS.dead.size() >= kMaxDead) gS.dead.erase(gS.dead.begin());
    gS.dead.push_back(f);
}

void followFoes()
{
    if (gS.me.mode != kDungeon)
    {
        if (gS.me.mode != kNone) { gS.foeScene = -1; gS.foes.clear(); gS.dead.clear(); gS.pending.clear(); gS.leaderInfo = 0; }
        return;
    }
    const int scene = gS.me.dun | (gS.me.floor << 8);
    if (scene != gS.foeScene) { gS.foeScene = scene; gS.foes.clear(); gS.dead.clear(); gS.pending.clear(); }
    std::vector<LocalFoe> now;
    for (int k = 0; k < kMaxFoes; k++)
    {
        u32 e = 0, t = 0, info = 0, nt = 0, gen = 0, sp = 0, hp = 0, x = 0, y = 0;
        if (!r32(kWildPtrs + 4 * k, e) || !validPtr(e) || !r32(e, t) || t != 1 || !r32(e + kEntInfo, info) || !validPtr(info)) continue;
        if (!r8(info + kInfoNotTeam, nt) || !nt) continue;
        r16(e + kEntGenId, gen); r16(info + 2, sp); r16(info + kInfoHp, hp); r32(e + kEntPix, x); r32(e + kEntPix + 4, y);
        LocalFoe f;
        f.f.gen = (u16)gen; f.f.species = (u16)sp; f.f.hp = (s16)hp; f.ent = e; f.info = info; f.x = (s32)x; f.y = (s32)y;
        f.stillSince = gS.frame;
        for (const LocalFoe& o : gS.foes)
            if (o.f.gen == f.f.gen && o.f.species == f.f.species)
            { f.stillSince = (o.x == f.x && o.y == f.y && o.f.hp == f.f.hp) ? o.stillSince : gS.frame; break; }
        if (f.f.hp != 0) now.push_back(f);
    }
    for (const LocalFoe& o : gS.foes)
    {
        bool still = o.gone;
        for (const LocalFoe& f : now) still = still || (f.f.gen == o.f.gen && f.f.species == o.f.species);
        if (!still && !inDead(o.f)) { Pending p; p.f = o.f; p.frame = gS.frame; gS.pending.push_back(p); }
    }
    gS.foes.swap(now);
    // L'expérience que notre chef reçoit pour un K.O. d'ici (un moment après) part avec lui chez les autres.
    u32 leaderInfo = 0, xp = 0;
    for (int k = 0; k < 4; k++)
    {
        u32 e = 0, t = 0, info = 0, ld = 0;
        if (r32(kLeaderPtr + 4 * k, e) && validPtr(e) && r32(e, t) && t == 1 && r32(e + kEntInfo, info) && validPtr(info) && r8(info + kInfoLeader, ld) && ld)
            leaderInfo = info;
    }
    if (leaderInfo)
    {
        u32 pend = 0;
        r32(leaderInfo + kInfoExp, xp);
        r32(leaderInfo + kInfoExpPending, pend);
        xp += pend;     // the game's K.O.s first land in the pending experience
    }
    if (leaderInfo && leaderInfo == gS.leaderInfo && xp > gS.leaderExp)
        for (Pending& p : gS.pending)
            if (!p.hasExp) { p.f.exp = (u16)std::min<u32>(xp - gS.leaderExp, 0xFFFF); p.hasExp = true; break; }
    gS.leaderInfo = leaderInfo;
    gS.leaderExp = xp;
    for (size_t i = 0; i < gS.pending.size();)
        if (gS.pending[i].hasExp || gS.frame - gS.pending[i].frame > 360) { addDead(gS.pending[i].f); gS.pending.erase(gS.pending.begin() + i); }
        else i++;
}

// Le K.O. d'un autre joueur : l'ennemi quitte notre étage comme le jeu libère une entité (type 0, invisible, hors de sa
// case), notre équipe reçoit l'expérience.  Seulement quand l'ennemi est immobile depuis un moment (pas en plein geste).
void applyRemoteFoes()
{
    if (gS.me.mode != kDungeon || gS.foeScene < 0) return;
    for (int r = 1; r <= 8; r++)
    {
        const Remote& R = gS.remotes[r];
        if (!R.active || R.ghost || R.p.mode != kDungeon || R.p.dun != gS.me.dun || R.p.floor != gS.me.floor) continue;
        for (LocalFoe& f : gS.foes)
        {
            if (f.gone || gS.frame - f.stillSince < 10) continue;
            const Foe* gone = nullptr;
            for (const Foe& x : R.dead) if (x.gen == f.f.gen && x.species == f.f.species) gone = &x;
            if (gone)
            {
                const Foe x = *gone;
                u32 tx = 0, ty = 0, tile = 0, onIt = 0;
                r16(f.ent + 4, tx); r16(f.ent + 6, ty);
                if ((s16)tx >= 0 && (s16)tx < 56 && (s16)ty >= 0 && (s16)ty < 32 && r32(kTilePtrs + ((s16)ty * 56 + (s16)tx) * 4, tile) && validPtr(tile)
                    && r32(tile + kTileMonster, onIt) && onIt == f.ent)
                    gNds->ARM9Write32(tile + kTileMonster, 0);
                gNds->ARM9Write16(f.info + kInfoHp, 0);
                gNds->ARM9Write8(f.ent + kEntVisible, 0);
                gNds->ARM9Write32(f.ent, 0);
                for (int k = 0; k < 4 && x.exp; k++)
                {
                    u32 e = 0, t = 0, info = 0, nt = 1, cur = 0, lvl = 100, dun = 0;
                    if (!r32(kLeaderPtr + 4 * k, e) || !validPtr(e) || !r32(e, t) || t != 1 || !r32(e + kEntInfo, info) || !validPtr(info) || !r8(info + kInfoNotTeam, nt) || nt) continue;
                    if (!r8(info + kInfoLevel, lvl) || lvl >= 100 || !r32(kDungeonPtr, dun) || !validPtr(dun)) continue;
                    // As AddExpPoints does: the game's next end of action pass adds it and plays the level up.
                    r32(info + kInfoExpPending, cur);
                    gNds->ARM9Write32(info + kInfoExpPending, cur + x.exp);
                    gNds->ARM9Write8(dun + kDunExpFlag, 1);
                    if (info == gS.leaderInfo) gS.leaderExp += x.exp;      // pas un K.O. à nous
                }
                f.gone = true;
                addDead(x);
                gS.sharedKos++;
                gS.sharedExp += x.exp;
                continue;
            }
            for (const Foe& o : R.foes)
                if (o.gen == f.f.gen && o.species == f.f.species && o.hp > 0 && o.hp < f.f.hp)
                { gNds->ARM9Write16(f.info + kInfoHp, (u16)o.hp); f.f.hp = o.hp; gS.hpSyncs++; }
        }
    }
}

void buildDrawList()
{
    std::vector<DrawItem> list;
    if (gS.me.mode != kNone)
        for (int r = 0; r <= 8; r++)
        {
            const Remote& R = gS.remotes[r];
            if (!R.active || R.spr.empty() || R.p.mode != gS.me.mode) continue;
            // Même étage du même donjon, ou même carte au sol (les deux octets portent alors l'id de la carte).
            if (R.p.dun != gS.me.dun || R.p.floor != gS.me.floor) continue;
            DrawItem it;
            // Donjon : la caméra est sur mon héros (128,108).  Sol : défilement de la carte, qui ne suit pas toujours le héros.
            const bool gr = gS.me.mode == kGround;
            it.sx = gr ? (int)(R.dx - gS.me.cx) + kGAnchorDx : kAnchorX + (int)(R.dx - gS.me.x);
            it.sy = gr ? (int)(R.dy - gS.me.cy) + kGAnchorDy : kAnchorY + (int)(R.dy - gS.me.y);
            it.spr = std::make_shared<Sprite>(R.spr);
            snprintf(it.name, sizeof(it.name), "%s", R.name);
            list.push_back(it);
            if (R.p.mate && R.matePlaced && !R.mateSpr.empty())
            {
                DrawItem m;
                m.sx = gr ? (int)(R.mdx - gS.me.cx) + kGAnchorDx : kAnchorX + (int)(R.mdx - gS.me.x);
                m.sy = gr ? (int)(R.mdy - gS.me.cy) + kGAnchorDy : kAnchorY + (int)(R.mdy - gS.me.y);
                m.spr = std::make_shared<Sprite>(R.mateSpr);
                m.name[0] = 0;
                list.push_back(m);
            }
        }
    std::sort(list.begin(), list.end(), [](const DrawItem& a, const DrawItem& b) { return a.sy < b.sy; });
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
        if (R.p.mate)
        {
            if (!R.matePlaced) { R.mdx = (float)R.p.mx; R.mdy = (float)R.p.my; R.matePlaced = true; }
            const float mx = R.p.mx - R.mdx, my = R.p.my - R.mdy;
            if (fabsf(mx) > 200 || fabsf(my) > 200) { R.mdx = (float)R.p.mx; R.mdy = (float)R.p.my; }
            else { R.mdx += mx * 0.35f; R.mdy += my * 0.35f; }
        }
        else R.matePlaced = false;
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
    // L'hôte tire une graine neuve quand plus personne n'est dans un donjon (lui ni un ami) : toute nouvelle entrée donne alors de
    // nouveaux étages, les mêmes pour ceux qui entrent ensuite pendant que quelqu'un y est (l'invité qui entre le premier garde la
    // graine que l'hôte lui a annoncée, l'hôte la reprend en entrant).
    bool anyIn = gS.me.mode == kDungeon;
    for (int r = 0; r <= 8; r++) anyIn = anyIn || (gS.remotes[r].active && !gS.remotes[r].ghost && gS.remotes[r].p.mode == kDungeon);
    if (gS.myRole == 1 && gS.peers > 0)
    {
        if (!gS.hostSeed || (wasAnyIn && !anyIn))
        {
            static std::mt19937 rng{ std::random_device{}() };
            gS.hostSeed = (rng() & 0xFFFFFF) | 1;
        }
    }
    else if (gS.peers == 0 && !gS.labSeed) gS.hostSeed = 0;
    wasAnyIn = anyIn;
    updatePatch();
    if (gS.me.mode == kDungeon) r32(kPreseedState, gS.dbgSeed);
    followFoes();
    applyRemoteFoes();
    // Capture là où les positions mettent les acteurs à l'écran : donjon, sur mon héros (128,108) ; sol, monde moins le défilement.
    if (gS.me.mode != kNone)
    {
        int ax = kAnchorX, ay = kAnchorY;
        if (gS.me.mode == kGround) { ax = gS.me.x - gS.me.cx + kGAnchorDx; ay = gS.me.y - gS.me.cy + kGAnchorDy; }
        Sprite s; if (captureHero(s, ax, ay)) gS.mySpr = std::move(s);
    }
    if (gS.me.mate)
    {
        int ax, ay;
        if (gS.me.mode == kGround) { ax = gS.me.mx - gS.me.cx + kGAnchorDx; ay = gS.me.my - gS.me.cy + kGAnchorDy; }
        else { ax = kAnchorX + gS.me.mx - gS.me.x; ay = kAnchorY + gS.me.my - gS.me.y; }
        Sprite s; if (captureHero(s, ax, ay)) gS.myMateSpr = std::move(s);
    }
    tickRemotes();
    buildDrawList();
}

namespace
{
int putSprite(u8* out, int n, const Sprite& s)
{
    out[n++] = (u8)s.w; out[n++] = (u8)s.h; out[n++] = (u8)(s8)s.ox; out[n++] = (u8)(s8)s.oy;
    for (int i = 0; i < 16; i++) { wr16(out + n, s.pal[i]); n += 2; }
    for (int i = 0; i < s.w * s.h; i += 2) out[n++] = (u8)(s.idx[i] | ((i + 1 < s.w * s.h ? s.idx[i + 1] : 0) << 4));
    return n;
}

bool getSprite(const u8* d, int len, int& n, Sprite& s)
{
    if (len < n + 4 + 32) return false;
    s.w = d[n]; s.h = d[n + 1]; s.ox = (s8)d[n + 2]; s.oy = (s8)d[n + 3]; n += 4;
    if (s.w <= 0 || s.h <= 0 || s.w > kMaxSpr || s.h > kMaxSpr) return false;
    for (int i = 0; i < 16; i++) { s.pal[i] = rd16(d + n); n += 2; }
    if (len < n + (s.w * s.h + 1) / 2) return false;
    s.idx.assign(s.w * s.h, 0);
    for (int i = 0; i < s.w * s.h; i++) s.idx[i] = (i & 1) ? (d[n + i / 2] >> 4) : (d[n + i / 2] & 15);
    n += (s.w * s.h + 1) / 2;
    toRgb(s);
    return true;
}
}

// Paquet, version 2 : [0] 2, [1] mode, [2] donjon, [3] étage, [4] direction, [5] marche, [6] espèce, [8] x, [12] y,
// [16] graine de l'hôte, [20] partenaire là, [21] son x, [25] son y, [29] ennemis vivants, [30] tombés, puis (gen, espèce,
// PV) et (gen, espèce, expérience) en u16, puis un octet (1 : sprite du héros, 2 : du partenaire) et les sprites.
int PmdCoopBlue::BuildPacket(u8* out, int max)
{
    if (!gS.active || max < 1400) return 0;                             // même hors carte : la graine de l'hôte doit partir avant le donjon
    const u32 t = nowMs();
    const bool newSpr = !gS.mySpr.empty() && gS.mySpr.hash != gS.sentHash;
    const bool newMate = gS.me.mate && !gS.myMateSpr.empty() && gS.myMateSpr.hash != gS.sentMateHash;
    if (t - gS.sentMs < 30 && !newSpr && !newMate) return 0;            // ~30 paquets par seconde au plus
    int n = 0;
    out[n++] = 2;                                                       // version
    out[n++] = gS.me.mode; out[n++] = gS.me.dun; out[n++] = gS.me.floor; out[n++] = gS.me.dir; out[n++] = gS.me.moving;
    wr16(out + n, gS.me.species); n += 2;
    wr32(out + n, (u32)gS.me.x); n += 4;
    wr32(out + n, (u32)gS.me.y); n += 4;
    wr32(out + n, gS.myRole == 1 ? gS.hostSeed : 0); n += 4;            // seule la graine de l'hôte fait foi
    out[n++] = gS.me.mate;
    wr32(out + n, (u32)gS.me.mx); n += 4;
    wr32(out + n, (u32)gS.me.my); n += 4;
    const int at = n;
    n += 2;
    int alive = 0, fallen = 0;
    for (const LocalFoe& f : gS.foes)
    {
        if (f.gone || alive >= kMaxFoes) continue;
        wr16(out + n, f.f.gen); wr16(out + n + 2, f.f.species); wr16(out + n + 4, (u16)f.f.hp); n += 6; alive++;
    }
    for (const Foe& f : gS.dead)
    {
        if (fallen >= kMaxDead) break;
        wr16(out + n, f.gen); wr16(out + n + 2, f.species); wr16(out + n + 4, f.exp); n += 6; fallen++;
    }
    out[at] = (u8)alive; out[at + 1] = (u8)fallen;
    // Un sprite par paquet au plus (le héros d'abord) : les deux ensemble ne tiennent pas toujours dans 1400 octets.
    // Chaque sprite part quand il change et au moins toutes les secondes (un ami qui arrive le reçoit vite).
    const bool withSpr = !gS.mySpr.empty() && (newSpr || t - gS.sprMs > 1000);
    const bool withMate = !withSpr && gS.me.mate && !gS.myMateSpr.empty() && (newMate || t - gS.mateMs > 1000);
    out[n++] = (u8)((withSpr ? 1 : 0) | (withMate ? 2 : 0));
    if (withSpr) { n = putSprite(out, n, gS.mySpr); gS.sentHash = gS.mySpr.hash; gS.sprMs = t; }
    if (withMate) { n = putSprite(out, n, gS.myMateSpr); gS.sentMateHash = gS.myMateSpr.hash; gS.mateMs = t; }
    gS.sentMs = t;
    return n;
}

void PmdCoopBlue::OnPacket(int role, const u8* d, int len, const char* name)
{
    if (!gS.active || role < 0 || role > 8 || len < 32 || d[0] != 2) return;
    const int alive = d[29], fallen = d[30];
    if (alive > kMaxFoes || fallen > kMaxDead || len < 31 + (alive + fallen) * 6 + 1) return;
    Remote& R = gS.remotes[role];
    R.active = true; R.ghost = false;
    snprintf(R.name, sizeof(R.name), "%s", name ? name : "");
    R.p.mode = d[1]; R.p.dun = d[2]; R.p.floor = d[3]; R.p.dir = d[4]; R.p.moving = d[5];
    R.p.species = rd16(d + 6); R.p.x = (s32)rd32(d + 8); R.p.y = (s32)rd32(d + 12);
    const u32 hs = rd32(d + 16);
    if (role == 1 && hs) gS.hostSeed = hs;                              // la graine de l'hôte, valable pour tous
    R.p.mate = d[20]; R.p.mx = (s32)rd32(d + 21); R.p.my = (s32)rd32(d + 25);
    R.lastRxMs = nowMs();
    int n = 31;
    R.foes.clear(); R.dead.clear();
    for (int i = 0; i < alive; i++, n += 6) { Foe f; f.gen = rd16(d + n); f.species = rd16(d + n + 2); f.hp = (s16)rd16(d + n + 4); R.foes.push_back(f); }
    for (int i = 0; i < fallen; i++, n += 6) { Foe f; f.gen = rd16(d + n); f.species = rd16(d + n + 2); f.exp = rd16(d + n + 4); R.dead.push_back(f); }
    const u8 sprites = d[n++];
    if (sprites & 1) { Sprite s; if (!getSprite(d, len, n, s)) return; R.spr = std::move(s); }
    if (sprites & 2) { Sprite s; if (!getSprite(d, len, n, s)) return; R.mateSpr = std::move(s); }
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
    const bool bA = gNds && (gNds->PowerControl9 & 0x8000) == 0;
    const GPU2D* g2 = gNds ? (bA ? &gNds->GPU.GPU2D_A : &gNds->GPU.GPU2D_B) : nullptr;
    char bg[96] = "";
    if (g2) snprintf(bg, sizeof(bg), " bgx=%d,%d,%d,%d bgy=%d,%d,%d,%d", g2->BGXPos[0], g2->BGXPos[1], g2->BGXPos[2], g2->BGXPos[3], g2->BGYPos[0], g2->BGYPos[1], g2->BGYPos[2], g2->BGYPos[3]);
    snprintf(out, max, "pmd act=%d mode=%d dun=%d etage=%d x=%d y=%d dir=%d esp=%d marche=%d role=%d peers=%d seed(host=%X lab=%X patche=%d etat=%X) draws=%d libre=%d mate=%d,%d,%d cam=%d,%d foes=%d dead=%d kos=%u xp=%u hpsync=%u",
             gS.active ? 1 : 0, gS.me.mode, gS.me.dun, gS.me.floor, gS.me.x, gS.me.y, gS.me.dir, gS.me.species, gS.me.moving,
             gS.myRole, gS.peers, gS.hostSeed, gS.labSeed, gS.patched ? 1 : 0, gS.dbgSeed, gDbgDraw, gDbgFree,
             gS.me.mate, gS.me.mx, gS.me.my, gS.me.cx, gS.me.cy, (int)gS.foes.size(), (int)gS.dead.size(), gS.sharedKos, gS.sharedExp, gS.hpSyncs);
    const size_t l = strlen(out);
    if (l + 1 < (size_t)max) snprintf(out + l, max - l, "%s spr=%dx%d,%d,%d mspr=%dx%d,%d,%d npx=%d,%d any=%d", bg, gS.mySpr.w, gS.mySpr.h, gS.mySpr.ox, gS.mySpr.oy, gS.myMateSpr.w, gS.myMateSpr.h, gS.myMateSpr.ox, gS.myMateSpr.oy,
                 (int)std::count_if(gS.mySpr.idx.begin(), gS.mySpr.idx.end(), [](u8 v) { return v != 0; }), (int)std::count_if(gS.myMateSpr.idx.begin(), gS.myMateSpr.idx.end(), [](u8 v) { return v != 0; }), wasAnyIn ? 1 : 0);
    for (int r = 0; r <= 8; r++)
    {
        const Remote& R = gS.remotes[r];
        if (!R.active) continue;
        const size_t k = strlen(out);
        if (k + 120 < (size_t)max)
            snprintf(out + k, max - k, " ami%d=%s,%d,%d,%d,mate%d,%d,%d,spr%dx%d,%d,%d,mspr%dx%d,%d,%d,mp%d", r, R.name, R.p.mode, R.p.x, R.p.y, R.p.mate, R.p.mx, R.p.my,
                     R.spr.w, R.spr.h, R.spr.ox, R.spr.oy, R.mateSpr.w, R.mateSpr.h, R.mateSpr.ox, R.mateSpr.oy, R.matePlaced);
    }
    if (g2 && gNds) for (int i = 0; i < 128; i++)
    {
        Obj o;
        if (!readObj(i, o) || o.y <= -60 || o.x <= -60) continue;
        const size_t k = strlen(out);
        if (k + 40 < (size_t)max) snprintf(out + k, max - k, " o%d=%d,%d,%dx%d", i, o.x, o.y, o.w, o.h);
    }
}
