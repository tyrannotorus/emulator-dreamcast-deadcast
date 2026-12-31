// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright 2026 tyrannotorus, from Deadcast (built on Flycast): https://github.com/tyrannotorus/emulator-dreamcast-deadcast
#pragma once
#include <string>

// Deadcast: the game's shader cache (core/rend/vulkan/shadercache.h, where these are)
namespace deadcast::shaders
{

// the game's, read before its first frame
void open();
// written, if pipelines were compiled since it was read or last written: as the menu opens
void save();
// deleted, the game going on with an empty one (Options); false with why
bool remove(std::string& error);
// a game's cache is open: the emulator plays it (not in a recomp module's host)
bool available();
// the game started with none saved: all are compiled as it first needs them
bool noneSaved();

}
