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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <QApplication>
#include <QCommandLineParser>
#include <QStringList>

#include "CLI.h"
#include "Platform.h"

using melonDS::Platform::Log;
using melonDS::Platform::LogLevel;

namespace CLI
{

CommandLineOptions* ManageArgs(QApplication& melon)
{
    QCommandLineParser parser;
    parser.addHelpOption();

    parser.addPositionalArgument("nds", "Nintendo DS ROM (or an archive file which contains it) to load into Slot-1");
    parser.addPositionalArgument("gba", "GBA ROM (or an archive file which contains it) to load into Slot-2");

    parser.addOption(QCommandLineOption({"b", "boot"}, "Whether to boot firmware on startup. Defaults to \"auto\" (boot if NDS rom given)", "auto/always/never", "auto"));
    parser.addOption(QCommandLineOption({"f", "fullscreen"}, "Start Coop Link DS in fullscreen mode"));

#ifdef ARCHIVE_SUPPORT_ENABLED
    parser.addOption(QCommandLineOption({"a", "archive-file"}, "Specify file to load inside an archive given (NDS)", "rom"));
    parser.addOption(QCommandLineOption({"A", "archive-file-gba"}, "Specify file to load inside an archive given (GBA)", "rom"));
#endif

    parser.addOption(QCommandLineOption("online-host", "Host an online relay room on launch"));
    parser.addOption(QCommandLineOption("online-join", "Join the online relay room with this code on launch", "code"));
    parser.addOption(QCommandLineOption("online-name", "Player name for the online room", "name"));
    parser.addOption(QCommandLineOption("online-relay", "Relay server (host[:port]) for the online room", "server"));
    parser.addOption(QCommandLineOption("online-codefile", "File where the hosted room code is written once known", "path"));

    parser.addOption(QCommandLineOption("battle-info", "Pokémon: show what each move would do to the opponent in the move menu"));
    parser.addOption(QCommandLineOption("battle-modern", "With --battle-info: this game uses the modern type chart"));
    parser.addOption(QCommandLineOption("skip-intro", "New Pokémon game: pass the opening, with a boy (m) or a girl (f)", "m|f"));
    parser.addOption(QCommandLineOption("intro-name", "Player name given in the game when the opening is passed", "name"));

    parser.process(melon);

    CommandLineOptions* options = new CommandLineOptions;

    options->fullscreen = parser.isSet("fullscreen");

    options->onlineHost = parser.isSet("online-host");
    if (parser.isSet("online-join")) options->onlineJoinCode = parser.value("online-join");
    if (parser.isSet("online-name")) options->onlineName = parser.value("online-name");
    if (parser.isSet("online-relay")) options->onlineRelay = parser.value("online-relay");
    if (parser.isSet("online-codefile")) options->onlineCodeFile = parser.value("online-codefile");
    options->battleInfo = parser.isSet("battle-info");
    options->battleModern = parser.isSet("battle-modern");
    if (parser.isSet("skip-intro")) options->skipIntro = parser.value("skip-intro");
    if (parser.isSet("intro-name")) options->introName = parser.value("intro-name");

    QStringList posargs = parser.positionalArguments();
    switch (posargs.size())
    {
        default:
            Log(LogLevel::Warn, "Too many positional arguments; ignoring 3 onwards\n");
        case 2:
            options->gbaRomPath = posargs[1];
        case 1:
            options->dsRomPath = posargs[0];
        case 0:
            break;
    }

    QString bootMode = parser.value("boot");
    if (bootMode == "auto")
    {
        options->boot = !posargs.empty();
    }
    else if (bootMode == "always")
    {
        options->boot = true;
    }
    else if (bootMode == "never")
    {
        options->boot = false;
    }
    else
    {
        Log(LogLevel::Error, "ERROR: -b/--boot only accepts auto/always/never as arguments\n");
        exit(1);
    }

#ifdef ARCHIVE_SUPPORT_ENABLED
    if (parser.isSet("archive-file"))
    {
        if (options->dsRomPath.has_value())
        {
            options->dsRomArchivePath = parser.value("archive-file");
        }
        else
        {
            Log(LogLevel::Error, "Option -a/--archive-file given, but no archive specified!");
        }
    }

    if (parser.isSet("archive-file-gba"))
    {
        if (options->gbaRomPath.has_value())
        {
            options->gbaRomArchivePath = parser.value("archive-file-gba");
        }
        else
        {
            Log(LogLevel::Error, "Option -A/--archive-file-gba given, but no archive specified!");
        }
    }
#endif

    return options;
}

}
