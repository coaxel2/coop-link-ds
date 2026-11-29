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
#include <string.h>

#include <algorithm>
#include <deque>
#include <string>
#include <vector>

#include <QString>

#include "AutoIntro.h"
#include "NDS.h"
#include "NDSCart.h"

using namespace melonDS;

namespace
{

enum : u32
{
    kA = 1u << 0,
    kStart = 1u << 3,
    kRight = 1u << 4,
    kLeft = 1u << 5,
    kUp = 1u << 6,
    kDown = 1u << 7,
};

struct Range
{
    int from, to;
    bool has(int n) const { return n >= from && n <= to; }
};

// A wrong press costs little: text ignores the D-pad, START and the touch screen,
// so those go before every A of a range of pages, around the screen that wants them.
struct Script
{
    const char* code;       // start of the game code
    int generation;         // name encoding: 4 or 5
    u32 firstKey;           // leaves the logos
    int bootFrames;         // before that key
    int gap;                // frames between two presses, until the name is typed
    u32 femaleKey;          // moves to the girl on the choice screen, 0: she is touched instead
    int femaleX, femaleY;   // where she is, on the bottom screen
    Range gender;           // presses preceded by that key or touch
    Range menu;             // presses preceded by DOWN, DOWN: "no thanks" in the tutorial menu
    Range touch;            // presses preceded by a touch at touchX, touchY
    int touchX, touchY;
    int rival;              // after the name, presses preceded by START: the rival keeps its default name
    int stopAfter;          // frames from the name to the moment the player can move
};

const Script kScripts[] = {
    { "IRE", 5, kA, 1200, 200, kRight, 0, 0, { 15, 21 }, { 0, -1 }, { 0, -1 }, 0, 0, 16, 9300 },
    { "IRD", 5, kA, 1200, 200, kRight, 0, 0, { 15, 21 }, { 0, -1 }, { 0, -1 }, 0, 0, 16, 9300 },
    { "IRB", 5, kA, 1200, 200, kRight, 0, 0, { 15, 22 }, { 0, -1 }, { 0, -1 }, 0, 0, 0, 8400 },
    { "IRA", 5, kA, 1200, 200, kRight, 0, 0, { 15, 22 }, { 0, -1 }, { 0, -1 }, 0, 0, 0, 8400 },
    { "IPK", 4, kStart, 1500, 240, 0, 191, 98, { 24, 29 }, { 0, -1 }, { 2, 4 }, 128, 150, 0, 3300 },
    { "IPG", 4, kStart, 1500, 240, 0, 191, 98, { 24, 29 }, { 0, -1 }, { 2, 4 }, 128, 150, 0, 3300 },
    { "CPU", 4, kStart, 1500, 240, kLeft, 0, 0, { 23, 28 }, { 9, 11 }, { 14, 18 }, 128, 96, 16, 7300 },
};

const int kHold = 4;                // frames a key stays down
const int kSettle = 30;             // frames after a key before the next one of a press
const int kMashGap = 90;            // between presses once only text and scenes are left
const int kGiveUp = 26000;          // no name by then: the script has lost its way
const int kRenamePasses[] = { 0, 300, 1200 };       // the game copies its name around

enum class Phase { Off, Waiting, Boot, BeforeName, AfterName, Done };

struct Step { u32 keys; bool touch; int x, y; };

struct State
{
    Phase phase = Phase::Off;
    bool female = false;
    QString name;
    const Script* script = nullptr;
    int frame = 0;
    int nextPress = 0;
    int press = 0;
    int nameFrame = -1;
    int doneFrame = -1;
    int renamePass = 0;
    int renamed = 0;
    std::deque<Step> queue;
    Step current = { 0, false, 0, 0 };
    int holdLeft = 0;
    int settleLeft = 0;
    std::deque<std::string> messages;
} gS;

void say(const char* text) { gS.messages.emplace_back(text); }

const Script* findScript(const char* code)
{
    for (const Script& s : kScripts)
        if (strncmp(code, s.code, strlen(s.code)) == 0)
            return &s;
    return nullptr;
}

u16 encodeGen4(char16_t c)
{
    if (c >= u'0' && c <= u'9') return u16(0x0121 + (c - u'0'));
    if (c >= u'A' && c <= u'Z') return u16(0x012B + (c - u'A'));
    if (c >= u'a' && c <= u'z') return u16(0x0145 + (c - u'a'));
    switch (c)
    {
    case u'À': return 0x015F;
    case u'Â': return 0x0161;
    case u'Ç': return 0x0166;
    case u'È': return 0x0167;
    case u'É': return 0x0168;
    case u'Ê': return 0x0169;
    case u'Ë': return 0x016A;
    case u'Î': return 0x016D;
    case u'Ï': return 0x016E;
    case u'Ô': return 0x0173;
    case u'Ù': return 0x0178;
    case u'Û': return 0x017A;
    case u'Ü': return 0x017B;
    case u'à': return 0x017F;
    case u'â': return 0x0181;
    case u'ç': return 0x0186;
    case u'è': return 0x0187;
    case u'é': return 0x0188;
    case u'ê': return 0x0189;
    case u'ë': return 0x018A;
    case u'î': return 0x018D;
    case u'ï': return 0x018E;
    case u'ô': return 0x0193;
    case u'ù': return 0x0198;
    case u'û': return 0x019A;
    case u'ü': return 0x019B;
    case u'.': return 0x01AE;
    case u'-': return 0x01BE;
    case u' ': return 0x01DE;
    default: return 0;
    }
}

const int kNameLength = 7;

// The name as typed: 7 times the letter A, in the game's encoding.
void markerBytes(u8* out)
{
    const u16 a = gS.script->generation == 4 ? 0x012B : 0x0041;
    for (int i = 0; i < kNameLength; i++)
    {
        out[i * 2] = u8(a & 0xFF);
        out[i * 2 + 1] = u8(a >> 8);
    }
}

bool nameTyped(NDS* nds)
{
    u8 marker[kNameLength * 2];
    markerBytes(marker);
    const u8* ram = nds->MainRAM;
    const u8* end = ram + nds->MainRAMMask + 1;
    return std::search(ram, end, marker, marker + sizeof(marker)) != end;
}

// Only the finished names: AAAAAAA followed by the end-of-string code.
void renameInMemory(NDS* nds)
{
    std::vector<u16> name;
    for (int i = 0; i < gS.name.size() && int(name.size()) < kNameLength; i++)
    {
        const char16_t c = gS.name.at(i).unicode();
        const u16 code = gS.script->generation == 4 ? encodeGen4(c) : u16(c);
        if (code) name.push_back(code);
    }
    if (name.empty()) return;

    u8 marker[kNameLength * 2 + 2];
    markerBytes(marker);
    marker[kNameLength * 2] = 0xFF;
    marker[kNameLength * 2 + 1] = 0xFF;
    u8* ram = nds->MainRAM;
    u8* end = ram + nds->MainRAMMask + 1;
    for (u8* p = std::search(ram, end, marker, marker + sizeof(marker)); p != end;
         p = std::search(p + 2, end, marker, marker + sizeof(marker)))
    {
        for (int i = 0; i <= kNameLength; i++)
        {
            const u16 code = i < int(name.size()) ? name[i] : 0xFFFF;
            p[i * 2] = u8(code & 0xFF);
            p[i * 2 + 1] = u8(code >> 8);
        }
        gS.renamed++;
    }
}

void finish(const char* message)
{
    gS.phase = Phase::Done;
    gS.doneFrame = gS.frame;
    gS.queue.clear();
    gS.current = { 0, false, 0, 0 };
    gS.holdLeft = gS.settleLeft = 0;
    say(message);
}

void queuePress()
{
    const Script& s = *gS.script;
    const int n = ++gS.press;
    if (gS.phase == Phase::BeforeName)
    {
        if (s.menu.has(n))
        {
            gS.queue.push_back({ kDown, false, 0, 0 });
            gS.queue.push_back({ kDown, false, 0, 0 });
        }
        if (gS.female && s.gender.has(n))
        {
            gS.queue.push_back({ s.femaleKey, s.femaleKey == 0, s.femaleX, s.femaleY });
            // Generation 5: on the "are you sure?" box, that key means No.  UP is back on Yes
            // and changes nothing on the choice screen.
            if (s.generation == 5) gS.queue.push_back({ kUp, false, 0, 0 });
        }
        if (s.touch.has(n)) gS.queue.push_back({ 0, true, s.touchX, s.touchY });
    }
    else if (gS.press <= s.rival)
    {
        gS.queue.push_back({ kStart, false, 0, 0 });
    }
    gS.queue.push_back({ kA, false, 0, 0 });
}

}

namespace AutoIntro
{

void Configure(bool female, const std::string& playerName)
{
    gS = State();
    gS.phase = Phase::Waiting;
    gS.female = female;
    gS.name = QString::fromStdString(playerName).trimmed();
}

u32 Input(u32 humanKeys, bool humanTouch, u32 keys)
{
    if (gS.phase == Phase::Off || gS.phase == Phase::Waiting || gS.phase == Phase::Done) return keys;
    // Not in the first second: the key that started the launch may still be down.
    if (gS.frame > 60 && ((humanKeys & 0xFFF) != 0xFFF || humanTouch))
    {
        finish("Introduction : tu reprends la main.");
        return keys;
    }
    if (gS.holdLeft > 0 && !gS.current.touch) keys &= ~gS.current.keys;
    return keys;
}

bool Touch(u16* x, u16* y)
{
    if (gS.phase == Phase::Off || gS.phase == Phase::Done || gS.holdLeft <= 0 || !gS.current.touch) return false;
    *x = u16(gS.current.x);
    *y = u16(gS.current.y);
    return true;
}

void AfterFrame(NDS* nds)
{
    if (gS.phase == Phase::Off) return;
    NDSCart::CartCommon* cart = nds ? nds->NDSCartSlot.GetCart() : nullptr;
    if (!cart) return;

    if (gS.phase == Phase::Waiting)
    {
        gS.script = findScript(cart->GetHeader().GameCode);
        if (!gS.script)
        {
            gS.phase = Phase::Off;
            return;
        }
        gS.phase = Phase::Boot;
        gS.nextPress = gS.script->bootFrames;
        say("Introduction en accéléré. Appuie sur une touche pour reprendre la main.");
    }

    const int frame = gS.frame++;

    if (gS.phase == Phase::Done)
    {
        // Run for the player's name too if they took over after typing it.
        if (gS.renamePass < int(std::size(kRenamePasses))
            && frame >= gS.doneFrame + kRenamePasses[gS.renamePass])
        {
            gS.renamePass++;
            if (gS.nameFrame >= 0) renameInMemory(nds);
        }
        return;
    }

    if (gS.phase == Phase::BeforeName && frame % 30 == 0 && nameTyped(nds))
    {
        gS.phase = Phase::AfterName;
        gS.nameFrame = frame;
        gS.press = 0;
    }
    if (gS.phase == Phase::BeforeName && frame > kGiveUp)
    {
        finish("Introduction : je n'ai pas trouvé la suite, à toi de jouer.");
        return;
    }
    if (gS.phase == Phase::AfterName && frame >= gS.nameFrame + gS.script->stopAfter)
    {
        finish("Introduction passée : à toi de jouer !");
        return;
    }

    if (gS.holdLeft > 0)
    {
        if (--gS.holdLeft == 0) gS.settleLeft = kSettle;
        return;
    }
    if (gS.settleLeft > 0)
    {
        gS.settleLeft--;
        return;
    }
    if (gS.queue.empty())
    {
        if (frame < gS.nextPress) return;
        if (gS.phase == Phase::Boot)
        {
            gS.phase = Phase::BeforeName;
            gS.queue.push_back({ gS.script->firstKey, false, 0, 0 });
            gS.nextPress = frame + gS.script->gap;
        }
        else
        {
            queuePress();
            const bool slow = gS.phase == Phase::BeforeName || gS.press <= gS.script->rival;
            gS.nextPress = frame + (slow ? gS.script->gap : kMashGap);
        }
    }
    gS.current = gS.queue.front();
    gS.queue.pop_front();
    gS.holdLeft = kHold;
}

bool FastForward()
{
    return gS.phase == Phase::Boot || gS.phase == Phase::BeforeName || gS.phase == Phase::AfterName;
}

bool TakeMessage(char* out, int max)
{
    if (gS.messages.empty() || max <= 0) return false;
    snprintf(out, max, "%s", gS.messages.front().c_str());
    gS.messages.pop_front();
    return true;
}

void Cancel()
{
    if (gS.phase != Phase::Off && gS.phase != Phase::Done) finish("Introduction : tu reprends la main.");
}

void DebugString(char* out, int max)
{
    snprintf(out, max, "intro phase=%d code=%s frame=%d press=%d nameFrame=%d done=%d renamed=%d",
             int(gS.phase), gS.script ? gS.script->code : "-", gS.frame, gS.press, gS.nameFrame, gS.doneFrame, gS.renamed);
}

}
