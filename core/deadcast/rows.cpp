// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright 2026 tyrannotorus, from Deadcast (built on Flycast): https://github.com/tyrannotorus/emulator-dreamcast-deadcast
//
// Deadcast's settings (rows.h). Not listed: the TV standard, which goes with the region, and the cable, VGA where the game takes it.
#include "rows.h"
#include "discs.h"
#include "reios/reios.h"
#include "shaders.h"
#include "types.h"
#include "ui.h"

#include <utility>
#include <vector>

namespace deadcast::rows
{
namespace
{

// each row's option, by the row's key: the option's own name string, so the same pointer in every copy of the row
std::vector<std::pair<const char *, Bound>>& bound()
{
	static std::vector<std::pair<const char *, Bound>> list;
	return list;
}

deadui::options::Setting row(config::Option<bool>& o, const char *name, const char *desc)
{
	bound().push_back({ o.getName().c_str(), { &o, nullptr } });
	return { o.getSection().c_str(), o.getName().c_str(), name, desc, { { "Off", 0 }, { "On", 1 } }, true,
			o.getDefault() ? 1 : 0 };
}

deadui::options::Setting row(config::Option<int>& o, const char *name, const char *desc,
		std::vector<std::pair<const char *, int>> choices)
{
	bound().push_back({ o.getName().c_str(), { nullptr, &o } });
	return { o.getSection().c_str(), o.getName().c_str(), name, desc, std::move(choices), false, o.getDefault() };
}

}

Bound option(const deadui::options::Setting& setting)
{
	for (const auto& [key, b] : bound())
		if (key == setting.key)
			return b;
	die("settings: a row with no option");
}

}

namespace deadui::options
{

using deadcast::rows::row;

namespace
{

// Region: those the disc runs on; all if it names none, or for a module (no disc read)
deadui::options::Setting regionRow()
{
	std::vector<std::pair<const char *, int>> all { { "Japan", 0 }, { "USA", 1 }, { "Europe", 2 } };
	std::vector<std::pair<const char *, int>> disc;
	for (const auto& region : all)
		if (ip_meta.supportsRegion(region.second))
			disc.push_back(region);
	if (disc.size() == 1)
		return row(config::Region, "Region", "This disc's only region.", std::move(disc));
	if (disc.empty())
		disc = std::move(all);
	disc.push_back({ "Default", 3 });
	return row(config::Region, "Region", "Applies on restart.", std::move(disc));
}

// Emulator's Delete Shader Cache: this game's, compiled again as it is needed
void deleteShaderCache()
{
	std::string error;
	if (deadcast::shaders::remove(error))
		ui::message("Shader cache deleted.");
	else
		ui::message("Shader cache not deleted: " + error);
}

}

const std::vector<Page>& pages()
{
	static const std::vector<Page> list {
		{ "Console", "Dreamcast settings.", {
			regionRow(),
			row(config::Language, "Language", "Applies on restart.",
					{ { "Japanese", 0 }, { "English", 1 }, { "German", 2 }, { "French", 3 }, { "Spanish", 4 },
					  { "Italian", 5 }, { "Default", 6 } }),
			row(config::FastGDRomLoad, "Fast GD-Rom", "Can cause some audio stutter"),
			row(config::VmuSound, "VMU Sounds", "VMU beeps."),
		}, {}, {
			{ "Change Disc", "Changes as the menu closes.", deadcast::discs::names, deadcast::discs::picked,
			  deadcast::discs::pick, deadcast::discs::changeable },
		} },
		{ "Emulator", "Deadcast settings.", {
			row(config::ShowFPS, "Show FPS", "Frame rate overlay."),
			row(config::TextureFiltering, "Texture Filter", "Texture smoothing.",
					{ { "Default", 0 }, { "Nearest", 1 }, { "Linear", 2 } }),
			row(config::Sh4Clock, "SH-4 CPU Frequency", "Overclock. Can smooth some games.",
					{ { "Default", 200 }, { "240 MHz", 240 } }),
			row(config::ThreadedAudio, "Threaded Audio", "Turning off can fix some games."),
			row(config::DSPEnabled, "Audio DSP", "Sound effects such as reverb. Slower."),
		}, {
			{ "Delete Shader Cache", "This game's. Rebuilt as it plays.", deleteShaderCache, deadcast::shaders::available },
		} },
	};
	return list;
}

}
