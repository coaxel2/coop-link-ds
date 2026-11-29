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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>
#include <sstream>

#include <SDL2/SDL.h>

#include <QApplication>
#include <QDialog>
#include <QEvent>
#include <QMessageBox>
#include <QTimer>

#include "B2Lab.h"
#include "AutoIntro.h"
#include "BattleInfo.h"
#include "ModRoulette.h"
#include "ModNuzlocke.h"
#include "B2Coop.h"
#include "PmdCoopExplorers.h"
#include "PmdCoopBlue.h"
#include "CoopCable.h"
#include "MpOnline.h"
#include "EmuInstance.h"
#include "NDS.h"
#include "GPU.h"
#include "MPInterface.h"
#include "LAN.h"

using namespace melonDS;

namespace
{

struct Lab
{
    int enabled = -1;               // -1 unknown, 0 off, 1 on
    std::string dir;

    long lastId = 0;
    long curId = 0;
    std::vector<std::string> prog;
    size_t pc = 0;
    std::vector<std::string> out;

    u32 holdMask = 0;               // DS key bits (1 = held)
    int holdLeft = 0;
    u32 heldMask = 0;               // "hold": stays pressed, without blocking, until "release"
    int releaseLeft = 0;
    int waitLeft = 0;
    int touchLeft = 0;
    u16 touchX = 0, touchY = 0;

    FILE* watchFile = nullptr;
    u32 watchAddr = 0, watchLen = 0;
    int watchLeft = 0;

    FILE* coopFile = nullptr;       // "coopwatch": co-op state, one line per frame
    int coopLeft = 0;

    u32 frame = 0;
};
Lab gLab;

std::string labPath(const std::string& file) { return gLab.dir + "/" + file; }

bool readText(const std::string& path, std::string& text)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    char buf[4096];
    size_t n;
    text.clear();
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
    fclose(f);
    return true;
}

void writeText(const std::string& path, const std::string& text)
{
    // Write then rename, so a reader polling the file never sees half of it.
    std::string tmp = path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) return;
    fwrite(text.data(), 1, text.size(), f);
    fclose(f);
    remove(path.c_str());
    rename(tmp.c_str(), path.c_str());
}

void logLine(const std::string& s) { gLab.out.push_back(s); }

int keyBit(const std::string& k)
{
    static const char* names[12] = { "A", "B", "SELECT", "START", "RIGHT", "LEFT", "UP", "DOWN", "R", "L", "X", "Y" };
    for (int i = 0; i < 12; i++) if (k == names[i]) return i;
    return -1;
}

void writeBMP(const std::string& path, const u32* top, const u32* bottom)
{
    const int w = 256, h = 384;
    const int rowBytes = w * 3;
    const int dataSize = rowBytes * h;
    u8 hdr[54] = {0};
    hdr[0] = 'B'; hdr[1] = 'M';
    u32 fileSize = 54 + dataSize;
    memcpy(hdr + 2, &fileSize, 4);
    u32 off = 54; memcpy(hdr + 10, &off, 4);
    u32 dib = 40; memcpy(hdr + 14, &dib, 4);
    s32 bw = w, bh = h; memcpy(hdr + 18, &bw, 4); memcpy(hdr + 22, &bh, 4);
    u16 planes = 1, bpp = 24; memcpy(hdr + 26, &planes, 2); memcpy(hdr + 28, &bpp, 2);
    memcpy(hdr + 34, &dataSize, 4);

    std::vector<u8> data(dataSize);
    for (int y = 0; y < h; y++)
    {
        const u32* src = (y < 192) ? (top + y * 256) : (bottom + (y - 192) * 256);
        u8* dst = &data[(h - 1 - y) * rowBytes];     // BMP rows go bottom-up
        for (int x = 0; x < w; x++)
        {
            u32 p = src[x];
            dst[x*3 + 0] = p & 0xFF;
            dst[x*3 + 1] = (p >> 8) & 0xFF;
            dst[x*3 + 2] = (p >> 16) & 0xFF;
        }
    }

    FILE* f = fopen(path.c_str(), "wb");
    if (!f) { logLine("shot: cannot write " + path); return; }
    fwrite(hdr, 1, 54, f);
    fwrite(data.data(), 1, data.size(), f);
    fclose(f);
}

void finish(const char* status)
{
    std::ostringstream s;
    s << "id " << gLab.curId << " " << status << " frame=" << gLab.frame << "\n";
    for (auto& l : gLab.out) s << l << "\n";
    writeText(labPath("out.txt"), s.str());
    gLab.out.clear();
    gLab.prog.clear();
    gLab.pc = 0;
}

void pollScript()
{
    std::string text;
    if (!readText(labPath("cmd.txt"), text)) return;
    long id = 0;
    if (sscanf(text.c_str(), "id %ld", &id) != 1 || id <= gLab.lastId) return;
    gLab.lastId = gLab.curId = id;
    gLab.prog.clear();
    gLab.pc = 0;
    gLab.out.clear();
    std::istringstream in(text);
    std::string line;
    std::getline(in, line);         // the id line
    while (std::getline(in, line))
    {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.empty() && line[0] != '#') gLab.prog.push_back(line);
    }
}

// Runs commands until one needs to wait for frames to pass.
void step(EmuInstance* inst)
{
    NDS* nds = inst->getNDS();
    while (gLab.pc < gLab.prog.size())
    {
        // A running watch does not block: it records alongside the next commands.
        if (gLab.holdLeft || gLab.releaseLeft || gLab.waitLeft || gLab.touchLeft) return;

        std::istringstream cmd(gLab.prog[gLab.pc++]);
        std::string op;
        cmd >> op;

        if (op == "press" || op == "hold")
        {
            std::string keys; int n = 1;
            cmd >> keys >> n;
            u32 mask = 0;
            std::stringstream ks(keys);
            std::string k;
            while (std::getline(ks, k, ','))
            {
                int b = keyBit(k);
                if (b < 0) { logLine(op + ": unknown key " + k); finish("error"); return; }
                mask |= 1u << b;
            }
            if (op == "hold")
            {
                gLab.heldMask = mask;
                continue;
            }
            gLab.holdMask = mask;
            gLab.holdLeft = (n > 0) ? n : 1;
            gLab.releaseLeft = 1;
        }
        else if (op == "release")
        {
            gLab.heldMask = 0;
        }
        else if (op == "wait")
        {
            int n = 1; cmd >> n;
            gLab.waitLeft = (n > 0) ? n : 1;
        }
        else if (op == "touch")
        {
            int x = 0, y = 0, n = 1;
            cmd >> x >> y >> n;
            gLab.touchX = (u16)x; gLab.touchY = (u16)y;
            gLab.touchLeft = (n > 0) ? n : 1;
        }
        else if (op == "dump")
        {
            std::string file; cmd >> file;
            FILE* f = fopen(labPath(file).c_str(), "wb");
            if (!f) { logLine("dump: cannot write " + file); continue; }
            fwrite(nds->MainRAM, 1, 0x400000, f);
            fclose(f);
        }
        else if (op == "vram")
        {
            // The banks A to G as they are (128, 128, 128, 128, 64, 16, 16 KB), then how the 3D
            // engine maps them: textures by 128 KB slot, their palettes by 16 KB slot.
            std::string file; cmd >> file;
            FILE* f = fopen(labPath(file).c_str(), "wb");
            if (!f) { logLine("vram: cannot write " + file); continue; }
            GPU& g = nds->GPU;
            fwrite(g.VRAM_A, 1, sizeof(g.VRAM_A), f);
            fwrite(g.VRAM_B, 1, sizeof(g.VRAM_B), f);
            fwrite(g.VRAM_C, 1, sizeof(g.VRAM_C), f);
            fwrite(g.VRAM_D, 1, sizeof(g.VRAM_D), f);
            fwrite(g.VRAM_E, 1, sizeof(g.VRAM_E), f);
            fwrite(g.VRAM_F, 1, sizeof(g.VRAM_F), f);
            fwrite(g.VRAM_G, 1, sizeof(g.VRAM_G), f);
            fclose(f);
            char line[200];
            snprintf(line, sizeof(line), "vram cnt=%02X %02X %02X %02X %02X %02X %02X tex=%X %X %X %X pal=%X %X %X %X %X %X %X %X",
                     g.VRAMCNT[0], g.VRAMCNT[1], g.VRAMCNT[2], g.VRAMCNT[3], g.VRAMCNT[4], g.VRAMCNT[5], g.VRAMCNT[6],
                     g.VRAMMap_Texture[0], g.VRAMMap_Texture[1], g.VRAMMap_Texture[2], g.VRAMMap_Texture[3],
                     g.VRAMMap_TexPal[0], g.VRAMMap_TexPal[1], g.VRAMMap_TexPal[2], g.VRAMMap_TexPal[3],
                     g.VRAMMap_TexPal[4], g.VRAMMap_TexPal[5], g.VRAMMap_TexPal[6], g.VRAMMap_TexPal[7]);
            logLine(line);
        }
        else if (op == "shot")
        {
            std::string file; cmd >> file;
            void* top; void* bottom;
            if (!nds->GPU.GetFramebuffers(&top, &bottom)) { logLine("shot: no RAM framebuffer (OpenGL renderer)"); continue; }
            std::vector<u32> t((u32*)top, (u32*)top + 256*192);
            std::vector<u32> b((u32*)bottom, (u32*)bottom + 256*192);
            B2Coop::DrawOverlay(t.data());
            BattleInfo::Draw(t.data(), b.data(), true);
            ModRoulette::Draw(t.data(), b.data());
            ModNuzlocke::Draw(t.data(), b.data());
            PmdCoopExplorers::Draw(t.data(), b.data());
            PmdCoopBlue::Draw(t.data(), b.data());
            writeBMP(labPath(file), t.data(), b.data());
        }
        else if (op == "save" || op == "load")
        {
            std::string file; cmd >> file;
            bool ok = B2Lab::StateIO(inst, op == "save", labPath(file).c_str());
            if (!ok) logLine(op + ": failed for " + file);
        }
        else if (op == "waitnz")
        {
            // waitnz ADDR [MAX [VALUE]] : the program stays on this line, one frame at a time, until the word at ADDR
            // is not 0 (or equals VALUE when given).
            static int tries = 0;
            std::string a, e; int maxFrames = 600;
            cmd >> a >> maxFrames >> e;
            const u32 addr = (u32)strtoul(a.c_str(), nullptr, 0);
            u32 v = 0;
            memcpy(&v, &nds->MainRAM[addr & nds->MainRAMMask & ~3u], 4);
            const bool met = e.empty() ? v != 0 : v == (u32)strtoul(e.c_str(), nullptr, 0);
            if (!met && tries < maxFrames) { tries++; gLab.pc--; gLab.waitLeft = 1; return; }
            logLine("waitnz " + a + (met ? " ok after " : " timeout after ") + std::to_string(tries));
            tries = 0;
        }
        else if (op == "pokep")
        {
            // pokep PTR OFF VAL : writes the byte VAL at (word at PTR) + OFF.
            std::string p, o, v;
            cmd >> p >> o >> v;
            u32 base = 0;
            memcpy(&base, &nds->MainRAM[(u32)strtoul(p.c_str(), nullptr, 0) & nds->MainRAMMask & ~3u], 4);
            if (base < 0x02000000 || base >= 0x03000000) { logLine("pokep: bad pointer " + p); continue; }
            nds->MainRAM[(base + (u32)strtoul(o.c_str(), nullptr, 0)) & nds->MainRAMMask] = (u8)strtoul(v.c_str(), nullptr, 0);
        }
        else if (op == "peek")
        {
            std::string a, l;
            cmd >> a >> l;
            u32 addr = (u32)strtoul(a.c_str(), nullptr, 0);
            int len = l.empty() ? 16 : (int)strtoul(l.c_str(), nullptr, 0);
            for (int i = 0; i < len; i += 16)
            {
                char line[160];
                int p = snprintf(line, sizeof(line), "%08X:", addr + i);
                for (int j = i; j < len && j < i + 16; j++)
                    p += snprintf(line + p, sizeof(line) - p, " %02X", nds->MainRAM[(addr + j) & nds->MainRAMMask]);
                logLine(line);
            }
        }
        else if (op == "watch")
        {
            std::string a, l, file; int n = 1;
            cmd >> a >> l >> n >> file;
            gLab.watchAddr = (u32)strtoul(a.c_str(), nullptr, 0);
            gLab.watchLen = (u32)strtoul(l.c_str(), nullptr, 0);
            if (gLab.watchFile) fclose(gLab.watchFile);
            gLab.watchFile = fopen(labPath(file).c_str(), "wb");
            if (!gLab.watchFile) { logLine("watch: cannot write " + file); continue; }
            gLab.watchLeft = (n > 0) ? n : 1;
        }
        else if (op == "gpu")
        {
            std::string tag; cmd >> tag;
            char line[200];
            snprintf(line, sizeof(line), "gpu %s: POWCNT1=%04X DISPCNT_A=%08X DISPCNT_B=%08X BRIGHT_A=%04X BRIGHT_B=%04X BLDCNT_A=%04X EVY_A=%u ALPHA_A=%04X",
                tag.c_str(), nds->PowerControl9, nds->GPU.GPU2D_A.DispCnt, nds->GPU.GPU2D_B.DispCnt,
                nds->GPU.MasterBrightnessA, nds->GPU.MasterBrightnessB,
                nds->GPU.GPU2D_A.BlendCnt, nds->GPU.GPU2D_A.EVY, nds->GPU.GPU2D_A.BlendAlpha);
            logLine(line);
            const GPU3D& g3 = nds->GPU.GPU3D;
            snprintf(line, sizeof(line), "    3D: DISP3DCNT=%04X FOGCOLOR=%08X FOGOFS=%04X FOGSHIFT=%u FOGDENS=%u..%u CLEAR=%08X",
                g3.RenderDispCnt, g3.RenderFogColor, g3.RenderFogOffset, g3.RenderFogShift,
                g3.RenderFogDensityTable[1], g3.RenderFogDensityTable[32], g3.RenderClearAttr1);
            logLine(line);
        }
        else if (op == "gpub")
        {
            // Engine B (the bottom screen, usually): what its layers show right now.
            std::string tag; cmd >> tag;
            const GPU2D& b = nds->GPU.GPU2D_B;
            char line[300];
            snprintf(line, sizeof(line), "gpub %s: DISPCNT=%08X POW=%04X", tag.c_str(), b.DispCnt, nds->PowerControl9);
            logLine(line);
            for (int i = 0; i < 4; i++)
            {
                const u16 cnt = b.BGCnt[i];
                const u32 mapBase = ((cnt >> 8) & 0x1F) * 0x800 + ((b.DispCnt >> 27) & 7) * 0x10000 * 0;
                u32 hash = 2166136261u;
                for (u32 k = 0; k < 0x800; k += 2)
                    hash = (hash ^ nds->GPU.ReadVRAM_BBG<u16>(mapBase + k)) * 16777619u;
                snprintf(line, sizeof(line), "  BG%d cnt=%04X x=%u y=%u map=%05X hash=%08X", i, cnt, b.BGXPos[i], b.BGYPos[i], mapBase, hash);
                logLine(line);
            }
            std::string objs;
            int active = 0;
            for (int i = 0; i < 128; i++)
            {
                const u16* o = (const u16*)&nds->GPU.OAM[0x400 + i * 8];
                if ((o[0] & 0x300) == 0x200) continue;          // hidden
                active++;
                char e[48];
                snprintf(e, sizeof(e), "%d:%03X,%03X,%04X ", i, o[1] & 0x1FF, o[0] & 0xFF, o[2]);
                if (objs.size() < 900) objs += e;
            }
            snprintf(line, sizeof(line), "  OBJ actifs=%d", active);
            logLine(line);
            logLine("  " + objs);
        }
        else if (op == "poke")
        {
            std::string a, v;
            cmd >> a >> v;
            u32 addr = (u32)strtoul(a.c_str(), nullptr, 0);
            nds->MainRAM[addr & nds->MainRAMMask] = (u8)strtoul(v.c_str(), nullptr, 0);
        }
        else if (op == "coopwatch")
        {
            int n = 1; std::string file;
            cmd >> n >> file;
            if (gLab.coopFile) fclose(gLab.coopFile);
            gLab.coopFile = fopen(labPath(file).c_str(), "wb");
            if (!gLab.coopFile) { logLine("coopwatch: cannot write " + file); continue; }
            gLab.coopLeft = (n > 0) ? n : 1;
        }
        else if (op == "pmd")
        {
            char line[900];
            if (PmdCoopBlue::Active()) PmdCoopBlue::DebugString(line, sizeof(line));
            else PmdCoopExplorers::DebugString(line, sizeof(line));
            logLine(line);
        }
        else if (op == "pmdseed")
        {
            std::string a; cmd >> a;
            PmdCoopExplorers::LabSeed((u32)strtoul(a.c_str(), nullptr, 0));
            PmdCoopBlue::LabSeed((u32)strtoul(a.c_str(), nullptr, 0));
        }
        else if (op == "pmdghost")
        {
            int sp = 0, dx = 0, dy = 0; cmd >> sp >> dx >> dy;
            if (PmdCoopBlue::Active()) PmdCoopBlue::LabGhost(dx, dy);       // Bleue : pmdghost 0 <dx> <dy> (le sprite est celui du héros)
            else PmdCoopExplorers::LabGhost(sp, dx, dy);
        }
        else if (op == "coop")
        {
            char line[512];
            B2Coop::DebugString(line, sizeof(line));
            logLine(line);
        }
        else if (op == "look")
        {
            // look [sex [colour]]: the sex shown (-1: the game's own, -2: unchanged) and the outfit colour
            int sex = -2, colour = -1;
            cmd >> sex >> colour;
            B2Coop::LabLook(sex, colour);
        }
        else if (op == "party")
        {
            // The party as the trades see it (CoopTrade.h): name, level, state, first bytes of the record.
            std::vector<ModNuzlocke::TradeMon> mons;
            if (!ModNuzlocke::TradeParty(nds, mons)) logLine("party: unreadable");
            logLine("party " + ModNuzlocke::TradeDebug());
            for (size_t i = 0; i < mons.size(); i++)
            {
                char line[200];
                snprintf(line, sizeof(line), "party %d: %s N.%d%s%s  %02X%02X%02X%02X (%d octets)", (int)i, mons[i].name.c_str(), mons[i].level,
                         mons[i].egg ? " oeuf" : "", mons[i].fit ? "" : " K.O.", mons[i].data[0], mons[i].data[1], mons[i].data[2], mons[i].data[3],
                         (int)mons[i].data.size());
                logLine(line);
            }
        }
        else if (op == "heroes")
        {
            B2Coop::LabHeroes(gLab.dir.c_str());
            logLine("heroes : hero0.txt, hero1.txt");
        }
        else if (op == "online")
        {
            // The online room: mode, links, code, the last word from the relay, and who is in.
            MpOnlineStatus s;
            MpOnlineGetStatus(&s);
            char line[512];
            snprintf(line, sizeof(line), "online mode=%d peers=%d pending=%d code=%s role=%d server=%s text=%s", s.mode, s.peers,
                     s.pending ? 1 : 0, s.code, s.myRole, s.server, s.text);
            std::string roster = line;
            for (int r = 1; r <= 8; r++)
                if (s.roster[r][0]) roster += " r" + std::to_string(r) + "=" + s.roster[r];
            logLine(roster);
        }
        else if (op == "cable")
        {
            char line[4096];
            CoopCable::DebugString(line, sizeof(line));
            logLine(line);
            int players = 0;
            if (MPInterface::GetType() == MPInterface_LAN)
                players = ((LAN&)MPInterface::Get()).GetNumPlayers();
            snprintf(line, sizeof(line), "mp type=%d recvTimeout=%d async=%d lanPlayers=%d wifi=%d fps=%.1f",
                (int)MPInterface::GetType(), MPInterface::Get().GetRecvTimeout(),
                MPInterface::Get().GetAsyncMode() ? 1 : 0, players, inst->mpPowered ? 1 : 0, inst->curFPS);
            logLine(line);
        }
        else if (op == "battle")
        {
            char line[900];
            BattleInfo::DebugString(line, sizeof(line));
            logLine(line);
            BattleInfo::DebugLines(line, sizeof(line));
            logLine(line);
        }
        else if (op == "roulette")
        {
            char line[400];
            ModRoulette::DebugString(line, sizeof(line));
            logLine(line);
        }
        else if (op == "nuz")
        {
            ModNuzlocke::DebugLines([](const char* l) { logLine(l); });
        }
        else if (op == "nuztrace")
        {
            int n = 1; std::string file;
            cmd >> n >> file;
            ModNuzlocke::LabTrace(labPath(file).c_str(), n);
        }
        else if (op == "nuzhp" || op == "nuzexp")
        {
            // nuzhp <slot> <hp | max>, nuzexp <slot> <exp>: written as the mods write
            std::string s, v;
            cmd >> s >> v;
            const int slot = atoi(s.c_str());
            bool ok = op == "nuzhp" ? ModNuzlocke::LabSetHp(slot, v == "max" ? -1 : atoi(v.c_str()))
                                     : ModNuzlocke::LabSetExp(slot, (u32)strtoul(v.c_str(), nullptr, 0));
            logLine(op + " " + s + " " + v + (ok ? " ok" : " refused"));
        }
        else if (op == "roulettenext")
        {
            int n = -1; cmd >> n;
            ModRoulette::ForceNext(n);
        }
        else if (op == "intro")
        {
            char line[200];
            AutoIntro::DebugString(line, sizeof(line));
            logLine(line);
        }
        else if (op == "introcancel")
        {
            AutoIntro::Cancel();
        }
        else if (op == "fast")
        {
            std::string v; cmd >> v;
            inst->fastForwardToggled = (v == "on");
        }
        else if (op == "log")
        {
            std::string rest; std::getline(cmd, rest);
            logLine(rest);
        }
        else
        {
            logLine("unknown command: " + op);
            finish("error");
            return;
        }
    }
    finish("ok");
}

}

namespace
{

// The lab's dialogs: never shown (WA_DontShowOnScreen is set before the window exists on the
// desktop), noted, then closed as if the player had pressed Escape.
class LabDialogGuard : public QObject
{
public:
    using QObject::QObject;

protected:
    bool eventFilter(QObject* object, QEvent* event) override
    {
        if (event->type() != QEvent::Polish && event->type() != QEvent::Show) return false;
        QDialog* dialog = qobject_cast<QDialog*>(object);
        if (!dialog || !dialog->isWindow()) return false;
        dialog->setAttribute(Qt::WA_DontShowOnScreen);
        if (event->type() == QEvent::Show)
        {
            QString text = dialog->windowTitle();
            if (QMessageBox* box = qobject_cast<QMessageBox*>(dialog)) text += " : " + box->text();
            if (FILE* f = fopen(labPath("dialogs.txt").c_str(), "a"))
            {
                fprintf(f, "%s\n", text.toUtf8().constData());
                fclose(f);
            }
            QTimer::singleShot(0, dialog, [dialog]() { dialog->reject(); });
            return true;    // its own showEvent never runs: no alert for the accessibility tools either
        }
        return false;
    }
};

}

void B2Lab::GuardDialogs()
{
    if (Enabled() && qApp) qApp->installEventFilter(new LabDialogGuard(qApp));
}

bool B2Lab::Enabled()
{
    if (gLab.enabled < 0)
    {
        const char* e = getenv("MELONDS_LAB");
        gLab.enabled = (e && e[0]) ? 1 : 0;
        if (gLab.enabled) gLab.dir = e;
    }
    return gLab.enabled == 1;
}

u32 B2Lab::Input(u32 mask)
{
    if (!Enabled()) return mask;
    mask &= ~gLab.heldMask;
    if (gLab.holdLeft > 0) mask &= ~gLab.holdMask;
    return mask;
}

bool B2Lab::StateIO(EmuInstance* inst, bool save, const char* path)
{
    return save ? inst->saveState(path) : inst->loadState(path);
}

bool B2Lab::Touch(u16* x, u16* y)
{
    if (!Enabled() || gLab.touchLeft <= 0) return false;
    *x = gLab.touchX; *y = gLab.touchY;
    return true;
}

void B2Lab::AfterFrame(EmuInstance* inst)
{
    if (!Enabled()) return;
    gLab.frame++;

    // Consume this frame's share of the timed commands.
    if (gLab.holdLeft > 0) gLab.holdLeft--;
    else if (gLab.releaseLeft > 0) gLab.releaseLeft--;
    if (gLab.waitLeft > 0) gLab.waitLeft--;
    if (gLab.touchLeft > 0) gLab.touchLeft--;
    if (gLab.watchLeft > 0 && gLab.watchFile)
    {
        NDS* nds = inst->getNDS();
        fprintf(gLab.watchFile, "%u", gLab.frame);
        for (u32 i = 0; i < gLab.watchLen; i++)
            fprintf(gLab.watchFile, " %02X", nds->MainRAM[(gLab.watchAddr + i) & nds->MainRAMMask]);
        fprintf(gLab.watchFile, "\n");
        if (--gLab.watchLeft == 0) { fclose(gLab.watchFile); gLab.watchFile = nullptr; }
    }
    if (gLab.coopLeft > 0 && gLab.coopFile)
    {
        NDS* nds = inst->getNDS();
        char line[512];
        B2Coop::DebugString(line, sizeof(line));
        fprintf(gLab.coopFile, "%u POW=%04X DA=%08X %s\n", gLab.frame, nds->PowerControl9, nds->GPU.GPU2D_A.DispCnt, line);
        if (--gLab.coopLeft == 0) { fclose(gLab.coopFile); gLab.coopFile = nullptr; }
    }

    // Heartbeat: frame count, the command being run and the real time per frame.
    if ((gLab.frame % 60) == 0)
    {
        static u32 lastTick = 0;
        u32 now = (u32)SDL_GetTicks();
        char hb[256];
        snprintf(hb, sizeof(hb), "frame=%u ms_per_frame=%.1f pc=%u/%u cmd=%s\n", gLab.frame,
            lastTick ? (now - lastTick) / 60.0 : 0.0, (unsigned)gLab.pc, (unsigned)gLab.prog.size(),
            (gLab.pc > 0 && gLab.pc <= gLab.prog.size()) ? gLab.prog[gLab.pc - 1].c_str() : "-");
        lastTick = now;
        writeText(labPath("status.txt"), hb);
    }

    if (gLab.prog.empty())
    {
        if ((gLab.frame % 4) == 0) pollScript();
        if (gLab.prog.empty()) return;
    }
    step(inst);
}
