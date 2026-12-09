#include "device.h"
#include "log/Log.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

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

// NextUI's JOY_* codes (workspace/<platform>/platform/platform.h); the Brick's L3 and R3 are its FN1 and FN2,
// its triggers trimui_inputd's axes 2 (L2) and 5 (R2)
constexpr Pad BrickPad { 1, 0, 3, 2, 4, 5, 2, 5, 9, 10, 6, 7, 8, 13, 14, true, "FN1", "FN2" };
constexpr Pad H700Pad { 0, 1, 3, 2, 4, 5, 10, 11, 9, 12, 6, 7, 8, 15, 16, false, "L3", "R3" };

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

}
