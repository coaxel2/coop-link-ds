/*
    Copyright 2021-2023 melonDS team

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

#ifndef CLI_H
#define CLI_H

#include <QApplication>
#include <QStringList>

#include <optional>

namespace CLI {

struct CommandLineOptions
{
    std::optional<QString> dsRomPath;
    std::optional<QString> dsRomArchivePath;
    std::optional<QString> gbaRomPath;
    std::optional<QString> gbaRomArchivePath;
    bool fullscreen;
    bool boot;

    // Online relay session started on launch (used by the co-op launcher):
    // host a room, or join one by code, without going through the dialogs.
    bool onlineHost = false;
    std::optional<QString> onlineJoinCode;
    std::optional<QString> onlineName;
    std::optional<QString> onlineRelay;
    std::optional<QString> onlineCodeFile;   // the room code is written there once known

    // New Pokémon game: pass the opening (see AutoIntro.h).  "m" or "f".
    bool battleInfo = false;
    bool battleModern = false;
    std::optional<QString> skipIntro;
    std::optional<QString> introName;
};

extern CommandLineOptions* ManageArgs(QApplication& melon);

}

#endif
