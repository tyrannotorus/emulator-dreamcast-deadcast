// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright 2026 tyrannotorus, from Deadcast (built on Flycast): https://github.com/tyrannotorus/emulator-dreamcast-deadcast
//
// Deadcast: the handheld it runs on, from NextUI's $PLATFORM: the TrimUI Brick (tg5040) or an Anbernic H700
// handheld (h700). The one binary serves both; what differs is asked here.
#pragma once
#include "types.h"

#include <string>

namespace deadcast::device
{

enum class Kind { Brick, H700 };

// $PLATFORM as NextUI sets it; any other value (or none) ends Deadcast with the reason in its log and on
// the console, before anything is drawn
Kind kind();
inline bool brick() { return kind() == Kind::Brick; }
inline bool h700() { return kind() == Kind::H700; }
// "tg5040" or "h700"
const char *platformName();
// The Vulkan driver to open directly: the H700's, malisx2 in the pak's lib/ (beside deadcast); empty on the Brick,
// whose system Vulkan loader is used, or if deadcast's own path cannot be read. A recomp module gets it as
// DEADCAST_VULKAN_DRIVER.
std::string vulkanDriver();

// the pad's buttons as the device's SDL numbers them on this handheld, and the d-pad as Deadcast's hat codes;
// NoCode where the handheld has none. L2 and R2 are axes (positive when pressed) on both.
constexpr u32 NoCode = ~0u;
struct Pad
{
	u32 a, b, x, y, l1, r1, l2, r2, l3, r3, select, start, menu, minus, plus;
	const char *l3Name, *r3Name;
};
const Pad& pad();
constexpr u32 PadUp = 256, PadDown = 257, PadLeft = 258, PadRight = 259;

}
