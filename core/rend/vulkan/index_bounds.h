// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright 2026 tyrannotorus, from Deadcast (built on Flycast): https://github.com/tyrannotorus/emulator-dreamcast-deadcast
//
// Deadcast: the smallest and largest vertex an indexed draw names, for drivers that size its vertex range from them
// (malisx2 on the H700: VulkanContext::SetIndexRange). Read from the frame's own copy of the indices (cached memory),
// not from the buffer the GPU reads (uncached, where the driver's own scan costs ~95 ns an index).
#pragma once
#include <cstdint>

extern "C" {
// idx[0..count): *lo = the smallest index; returns the largest index other than the primitive restart index
// (0xFFFFFFFF) plus 1, or 0 when there is none (count 0, or all restart). A53 assembly (index_bounds.cpp).
uint32_t deadcast_index_bounds(const uint32_t *idx, uint32_t count, uint32_t *lo);
}
