// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright 2026 tyrannotorus, from Deadcast (built on Flycast): https://github.com/tyrannotorus/emulator-dreamcast-deadcast
#include "device.h"
#include "log/Log.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

namespace deadcast::device
{

namespace
{

Kind detect()
{
	const char *platform = getenv("PLATFORM");
	if (platform != nullptr && strcmp(platform, "tg5040") == 0)
		return Kind::Brick;
	if (platform != nullptr && strcmp(platform, "h700") == 0)
		return Kind::H700;
	ERROR_LOG(COMMON, "Deadcast runs on NextUI's tg5040 or h700, not on PLATFORM=%s", platform != nullptr ? platform : "(none)");
	fprintf(stderr, "Deadcast runs on NextUI's tg5040 or h700, not on PLATFORM=%s\n", platform != nullptr ? platform : "(none)");
	exit(1);
}

// The Brick: NextUI's JOY_* codes (workspace/tg5040/platform/platform.h), its L3 and R3 its FN1 and FN2, its triggers
// trimui_inputd's axes 2 (L2) and 5 (R2). The H700: NextUI's SDL numbers its keys the same way (A 1, B 0, the
// triggers axes 2 and 5), read on the RG40XXH; NextUI's h700 JOY_* (A 0, B 1, the triggers buttons 10 and 11) are not
// what its SDL gives.
constexpr Pad BrickPad { 1, 0, 3, 2, 4, 5, 2, 5, 9, 10, 6, 7, 8, 13, 14, "FN1", "FN2" };
constexpr Pad H700Pad { 1, 0, 3, 2, 4, 5, 2, 5, 9, 10, 6, 7, 8, 13, 14, "L3", "R3" };

}

Kind kind()
{
	static const Kind k = detect();
	return k;
}

const char *platformName()
{
	return brick() ? "tg5040" : "h700";
}

const Pad& pad()
{
	return brick() ? BrickPad : H700Pad;
}

std::string vulkanDriver()
{
	if (brick())
		return "";
	char exe[512];
	const ssize_t len = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	if (len <= 0)
		return "";
	exe[len] = '\0';
	const std::string path(exe);
	return path.substr(0, path.rfind('/')) + "/lib/libvulkan_malisx2.so";
}

}
