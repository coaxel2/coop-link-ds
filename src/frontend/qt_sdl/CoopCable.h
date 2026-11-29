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

// ---------------------------------------------------------------------------
// Co-op "cable": a direct UDP link between two players' emulators, so the DS's
// own wireless works between them over the internet (Union Room trades and
// battles, and any other local-wireless game mode).
//
// melonDS's LAN mode already carries that wireless between machines, but only
// when the host is reachable and close: the online relay is about 90 ms away
// from each player, far too slow for the wireless timing.  So once the relay
// link is up, both emulators swap their UDP addresses over it (signalling),
// punch through their routers, and each side runs a local LAN session whose
// datagrams this module forwards over the direct path:
//   host:    LAN host on 127.0.0.1:7064  <->  cable  <->  peer
//   joiner:  LAN client -> 127.0.0.1:<cable port>  <->  cable  <->  peer
// The joiner starts its LAN client only once the host says its LAN host is up.
//
// Env (debug tooling): MELONDS_CABLE_DELAY_MS=<n> delays every packet this
// side sends by n ms, to try the wireless at internet latencies on one PC.
// ---------------------------------------------------------------------------

#ifndef COOPCABLE_H
#define COOPCABLE_H

#include "types.h"

namespace CoopCable
{

enum class State { Off, Gathering, Checking, Connected, Failed };

// Bridge frame tag of a signalling payload.
const melonDS::u8 kTag = 0xB3;

// Emulation thread, from the bridge pump.
void Start(bool lanHost);           // a peer is linked through the online relay
void Stop();                        // the online session ended
bool Running();
int TakeSignal(melonDS::u8* out, int max);          // signalling payload to send (0 = none)
void OnSignal(const melonDS::u8* data, int len);    // signalling payload from the peer

// Emulation thread, between frames: LAN session changes to apply, and the
// outcome reported back.
struct LanRequest
{
    int kind = 0;                   // 1 start LAN host, 2 start LAN client, 3 end the LAN session
    char connectTo[64] = "";        // kind 2: where the LAN client connects
};
bool TakeLanRequest(LanRequest* out);
void LanStarted(bool ok);           // after a kind 1/2 request
void LanEnded();                    // after a kind 3 request
bool LanActive();                   // a LAN session started for the cable is running

// On-screen messages, one per call; false when there is none.
bool TakeMessage(char* out, int max);

// Smoothed round trip of the direct path, ms (0 = not connected).
State GetState(int* rttMs);

// Diagnostics: a line for stdout and for the recent log the test lab reads.
void Log(const char* fmt, ...);
void DebugString(char* out, int max);

}

#endif // COOPCABLE_H
