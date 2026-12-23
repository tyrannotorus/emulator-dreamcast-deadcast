// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright 2026 tyrannotorus, from Deadcast (built on Flycast): https://github.com/tyrannotorus/emulator-dreamcast-deadcast
//
// Deadcast: a game on several discs (discs.h)
#include "discs.h"
#include "netplay.h"
#include "imgread/common.h"
#include "oslib/oslib.h"
#include "oslib/storage.h"
#include "reios/reios.h"
#include "stdclass.h"
#include "types.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace deadcast::discs
{
namespace
{

// what a disc's IP.BIN says of it
struct Header
{
	std::string product;	// the product number, every disc of a game's the same
	int number = 0;			// this disc, from 1
	int count = 0;			// the game's discs
};

// "1/2  " after "GD-ROM": disc 1 of 2; false for anything else
bool parse(const ip_meta_t& ip, Header& header)
{
	if (memcmp(ip.hardware_id, "SEGA SEGAKATANA ", sizeof(ip.hardware_id)) != 0)
		return false;
	header.product = trim_trailing_ws(std::string(ip.product_number, sizeof(ip.product_number)));
	header.product = header.product.c_str();
	const char *n = ip.disk_num;
	if (n[0] < '1' || n[0] > '9' || n[1] != '/' || n[2] < '1' || n[2] > '9')
		return false;
	header.number = n[0] - '0';
	header.count = n[2] - '0';
	return !header.product.empty() && header.number <= header.count;
}

// a disc image's header, read as the boot reads it; false with why
bool readHeader(const std::string& path, Header& header, std::string& error)
{
	std::unique_ptr<Disc> disc;
	try {
		disc.reset(OpenDisc(path));
	} catch (const FlycastException& e) {
		error = e.what();
		return false;
	}
	u8 sector[2048];
	disc->ReadSectors(disc->GetBaseFAD(), 1, sector, sizeof(sector));
	ip_meta_t ip;
	memcpy(&ip, sector, sizeof(ip));
	if (!parse(ip, header))
	{
		error = "no disc number in its header";
		return false;
	}
	return true;
}

struct Found
{
	int number;
	std::string path;
};

// The game's discs: the search's result (under mutex, done once it ended), and the one in the drive (the render
// thread's, the emulator stopped). Never freed: the search's thread may outlive the game's end.
struct Discs
{
	std::mutex mutex;
	std::condition_variable ended;
	bool done = false;
	std::vector<Found> found;	// by number, the disc started too

	std::string product;		// the disc started's header
	int count = 0;
	int started = 0;
	std::string startedPath;
	int inDrive = 0;			// the disc in the drive
	int picked = 0;				// Change Disc's pick, put in as the menu closes (0: none)
};

Discs& discs()
{
	static Discs *d = new Discs;
	return *d;
}

// the disc images in the started disc's folder, their headers read: the ones of this game's discs kept
void search()
{
	Discs& d = discs();
	const auto start = std::chrono::steady_clock::now();
	std::vector<Found> found { { d.started, d.startedPath } };
	int read = 0;
	long longest = 0;
	std::string dir;
	try {
		dir = hostfs::storage().getParentPath(d.startedPath);
		for (const hostfs::FileInfo& file : hostfs::storage().listContent(dir))
		{
			if (file.isDirectory || file.path == d.startedPath)
				continue;
			const std::string ext = get_file_extension(file.name);
			if (ext != "chd" && ext != "gdi" && ext != "cdi" && ext != "cue")
				continue;
			const auto t = std::chrono::steady_clock::now();
			Header header;
			std::string error;
			const bool ok = readHeader(file.path, header, error);
			const long ms = (long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t).count();
			longest = std::max(longest, ms);
			read++;
			if (!ok)
				INFO_LOG(GDROM, "Deadcast: discs: %s: %s (%ld ms)", file.name.c_str(), error.c_str(), ms);
			else if (header.product == d.product && header.count == d.count)
				found.push_back({ header.number, file.path });
		}
	} catch (const FlycastException& e) {
		ERROR_LOG(GDROM, "Deadcast: discs: the folder %s could not be read: %s", dir.c_str(), e.what());
	}
	std::stable_sort(found.begin(), found.end(), [](const Found& a, const Found& b) { return a.number < b.number; });
	const long total = (long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
	NOTICE_LOG(GDROM, "Deadcast: discs: %s is %d discs; %d disc images in %s read in %ld ms (the longest %ld ms)",
			d.product.c_str(), d.count, read, dir.c_str(), total, longest);
	for (int n = 1; n <= d.count; n++)
	{
		bool any = false;
		for (const Found& f : found)
			if (f.number == n)
			{
				NOTICE_LOG(GDROM, "Deadcast: discs: disc %d: %s", n, f.path.c_str());
				any = true;
			}
		if (!any)
			WARN_LOG(GDROM, "Deadcast: discs: disc %d not found", n);
	}
	std::lock_guard<std::mutex> lock(d.mutex);
	d.found = std::move(found);
	d.done = true;
	d.ended.notify_all();
}

// the search's result, once it has ended
const std::vector<Found>& found()
{
	Discs& d = discs();
	std::unique_lock<std::mutex> lock(d.mutex);
	d.ended.wait(lock, [&d] { return d.done; });
	return d.found;
}

// the state file's: the disc in the drive as it was saved
std::string discFile(const std::string& stateFile)
{
	return stateFile + ".disc";
}

}

void find()
{
	Discs& d = discs();
	if (!d.startedPath.empty())
	{
		// the game started again (two players): with the disc it started from
		d.inDrive = d.started;
		return;
	}
	if (!settings.platform.isConsole() || settings.content.path.empty())
		return;
	Header header;
	if (!parse(ip_meta, header) || header.count < 2)
		return;
	d.product = header.product;
	d.count = header.count;
	d.started = header.number;
	d.inDrive = header.number;
	d.startedPath = settings.content.path;
	NOTICE_LOG(GDROM, "Deadcast: discs: %s is disc %d of %d: looking for the others", d.product.c_str(), d.started, d.count);
	std::thread(search).detach();
}

bool changeable()
{
	return discs().count > 1 && !netplay::twoPlayerRun();
}

std::vector<std::string> names()
{
	Discs& d = discs();
	if (d.count < 2)
		return { "Disc 1" };
	const std::vector<Found>& list = found();
	std::vector<std::string> names;
	for (int n = 1; n <= d.count; n++)
	{
		const bool any = std::any_of(list.begin(), list.end(), [n](const Found& f) { return f.number == n; });
		names.push_back("Disc " + std::to_string(n) + (any ? "" : " (not found)"));
	}
	return names;
}

int picked()
{
	Discs& d = discs();
	if (d.count < 2)
		return 0;
	return (d.picked != 0 ? d.picked : d.inDrive) - 1;
}

void pick(int index)
{
	Discs& d = discs();
	if (d.count >= 2)
		d.picked = index + 1;
}

void menuClosed(bool toGame)
{
	Discs& d = discs();
	const int number = d.picked;
	d.picked = 0;
	if (!toGame || number == 0 || number == d.inDrive)
		return;
	for (const Found& f : found())
		if (f.number == number)
		{
			gdr::changeDisc(f.path);
			d.inDrive = number;
			return;
		}
	WARN_LOG(GDROM, "Deadcast: discs: disc %d picked, not found", number);
	os_notify(("Disc " + std::to_string(number) + " not found.").c_str(), 5000);
}

bool changing()
{
	return gdr::changingDisc();
}

bool stateSaved(const std::string& stateFile, std::string& error)
{
	Discs& d = discs();
	const std::string file = discFile(stateFile);
	if (d.count < 2)
		return true;
	FILE *f = fopen(file.c_str(), "w");
	if (f == nullptr)
	{
		error = file + ": " + strerror(errno);
		return false;
	}
	const bool ok = fprintf(f, "%s %d/%d\n", d.product.c_str(), d.inDrive, d.count) > 0;
	if (fclose(f) != 0 || !ok)
	{
		error = file + ": not written";
		return false;
	}
	return true;
}

bool beforeLoad(const std::string& stateFile, std::string& error)
{
	Discs& d = discs();
	if (d.count < 2)
		return true;
	// A state with no file beside it was saved before Deadcast could change discs: with the disc started in the drive
	int number = d.started;
	const std::string file = discFile(stateFile);
	if (FILE *f = fopen(file.c_str(), "r"))
	{
		char product[32] = "";
		int n = 0, count = 0;
		const int read = fscanf(f, "%31s %d/%d", product, &n, &count);
		fclose(f);
		if (read != 3 || product != d.product || count != d.count || n < 1 || n > count)
		{
			error = "Its disc record is damaged.";
			ERROR_LOG(SAVESTATE, "Deadcast: discs: %s: not a disc of %s", file.c_str(), d.product.c_str());
			return false;
		}
		number = n;
	}
	// the state's disc, not one picked before the load
	if (number == d.inDrive)
	{
		d.picked = 0;
		return true;
	}
	for (const Found& f : found())
		if (f.number == number)
		{
			try {
				gdr::putDisc(f.path);
			} catch (const FlycastException& e) {
				error = "Disc " + std::to_string(number) + " could not be read.";
				ERROR_LOG(SAVESTATE, "Deadcast: discs: %s: %s", f.path.c_str(), e.what());
				return false;
			}
			NOTICE_LOG(SAVESTATE, "Deadcast: discs: disc %d put in for the state", number);
			d.inDrive = number;
			d.picked = 0;
			return true;
		}
	error = "Disc " + std::to_string(number) + " not found.";
	return false;
}

}
