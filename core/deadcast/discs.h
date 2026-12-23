// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright 2026 tyrannotorus, from Deadcast (built on Flycast): https://github.com/tyrannotorus/emulator-dreamcast-deadcast
#pragma once
#include <string>
#include <vector>

// Deadcast: a game on several discs. Each disc's own header says which it is (its IP.BIN: the product number, and
// "1/2" for disc 1 of 2): the other discs are found by their headers, never by their file names, in the folder of the
// disc started. Only for a disc whose header says it is one of several; a disc image whose header does not (many CD-R
// images carry another game's) takes no part.
//
// The disc started stays the game's name for its save states, settings and shader cache: a state records the disc that
// was in the drive (a file beside it), and loading it puts that disc back in first.
namespace deadcast::discs
{

// as the game starts, its header read (ip_meta): the search on a thread, if its disc is one of several
void find();
// the game is on several discs, and no two-player game: Console's Change Disc
bool changeable();
// Console's Change Disc, Left/Right: "Disc 1" to the game's last, one not found saying so (a game on one disc: "Disc 1",
// the row greyed); the disc in the drive, or the one picked since; a disc picked (by its index)
std::vector<std::string> names();
int picked();
void pick(int index);
// the menu closed: back to the game, the disc picked changed as a player would (the lid opened, the disc put in a
// second of the game's time later); otherwise (Quit, Restart) the pick dropped
void menuClosed(bool toGame);
// a state just saved to this file: the disc in the drive recorded beside it (several discs only); false with why
bool stateSaved(const std::string& stateFile, std::string& error);
// a state about to be loaded from this file: the disc it was saved with put in the drive first; false with why
// (the disc not found: nothing changed)
bool beforeLoad(const std::string& stateFile, std::string& error);
// a change under way: the lid open (no state saved then)
bool changing();

}
