// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright 2026 tyrannotorus, from Deadcast (built on Flycast): https://github.com/tyrannotorus/emulator-dreamcast-deadcast
#include "panel.h"
#include "deadcast/device.h"
#include "hw/pvr/spg.h"
#include "log/Log.h"
#include "oslib/oslib.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <cstring>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace
{
// in NextUI's mode: its pages before, ours from there. The Brick's fb0 has room for NextUI's 16 and ours and two
// for pictures after them; the H700's six pages at 640 x 480 are NextUI's two (pictures go there) and our four.
u32 firstPage()
{
	return deadcast::device::brick() ? 16 : 2;
}
// Allwinner's dma-buf export of the framebuffer's memory
struct FbDmabuf
{
	u32 fd;
	u32 flags;
};
constexpr unsigned long FBIOGET_DMABUF = _IOR('F', 0x21, FbDmabuf);
}

u32 Panel::framePages = 0;

u32 Panel::pages()
{
	return framePages != 0 ? framePages : deadcast::device::brick() ? 5 : 4;
}

bool Panel::init(vk::PhysicalDevice physicalDevice, vk::Device device, std::string& error)
{
	u32 Pages = deadcast::device::brick() ? 5 : 4;	// an H700's worked out from fb0 below
	this->device = device;
	fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
	if (fd < 0)
	{
		error = std::string("/dev/fb0: ") + strerror(errno);
		return false;
	}
	fb_fix_screeninfo fix{};
	if (ioctl(fd, FBIOGET_VSCREENINFO, &var) != 0 || ioctl(fd, FBIOGET_FSCREENINFO, &fix) != 0)
	{
		error = "fb0: no screen info";
		return false;
	}
	if (var.bits_per_pixel != 32 || var.red.offset != 16 || var.green.offset != 8 || var.blue.offset != 0)
	{
		error = "fb0 is not BGRA8";
		return false;
	}
	nativeLine = fix.line_length;
	void *map = mmap(nullptr, fix.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (map != MAP_FAILED)
	{
		mapped = (u8 *)map;
		mappedSize = fix.smem_len;
	}
	else
		WARN_LOG(RENDERER, "Panel: fb0 not mapped: %s", strerror(errno));
	const double line = var.xres + var.left_margin + var.right_margin + var.hsync_len;
	const double rows = var.yres + var.upper_margin + var.lower_margin + var.vsync_len;
	const double hz = var.pixclock != 0 ? 1e12 / (var.pixclock * line * rows) : 60.0;
	refresh = hz >= 30 && hz <= 120 ? (float)hz : 60.f;

	// the Brick: 640 x 480, scaled by the display engine (a 4:3 picture on its 4:3 panel). An H700: the screen's own size,
	// NextUI's: 640 x 480 drawn into it as it is, the rest black (VulkanContext::DrawFrame's window box), never
	// stretched to the screen's shape (an RG SP's 720 x 480); straight into its pages where the screen is 640 x 480. Its
	// mode's height only raised to all of fb0's pages, showing NextUI's page until the first frame.
	mode = var;
	if (deadcast::device::h700())
	{
		mode.yres_virtual = fix.smem_len / fix.line_length;
		if (ioctl(fd, FBIOPUT_VSCREENINFO, &mode) != 0 || ioctl(fd, FBIOGET_VSCREENINFO, &mode) != 0
				|| ioctl(fd, FBIOGET_FSCREENINFO, &fix) != 0 || mode.xres != var.xres || mode.yres != var.yres)
		{
			WARN_LOG(RENDERER, "Panel: fb0's height not raised to all of its pages");
			restoreMode();
			mode = var;
			ioctl(fd, FBIOGET_FSCREENINFO, &fix);
		}
	}
	else if (var.xres >= 640 && var.yres >= 480)
	{
		mode.xres = 640;
		mode.yres = 480;
		mode.xres_virtual = 640;
		mode.xoffset = mode.yoffset = 0;
		if (ioctl(fd, FBIOPUT_VSCREENINFO, &mode) != 0 || ioctl(fd, FBIOGET_VSCREENINFO, &mode) != 0
				|| ioctl(fd, FBIOGET_FSCREENINFO, &fix) != 0 || mode.xres != 640 || mode.yres != 480)
		{
			WARN_LOG(RENDERER, "Panel: fb0 cannot be 640 x 480, the panel's size then");
			restoreMode();
			mode = var;
			ioctl(fd, FBIOGET_FSCREENINFO, &fix);
		}
	}
	firstRow = firstPage() * var.yres;
	lineLength = fix.line_length;
	pageRows = mode.yres;
	borrow = false;
	const u32 imageWidth = fix.line_length / 4;
	// as wide as fb0's lines: frames are drawn in its first mode.xres columns
	vk::ExternalMemoryImageCreateInfo external(vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT);
	// the H700: frames drawn straight into pages, a page copied into another to be shown again (VulkanContext::
	// DirectFrames)
	vk::ImageUsageFlags usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferSrc;
	if (deadcast::device::h700())
		usage |= vk::ImageUsageFlagBits::eTransferDst;
	const vk::ImageCreateInfo imageCreateInfo(vk::ImageCreateFlags(), vk::ImageType::e2D, format(), vk::Extent3D(imageWidth, mode.yres, 1), 1, 1,
			vk::SampleCountFlagBits::e1, vk::ImageTiling::eLinear, usage,
			vk::SharingMode::eExclusive, nullptr, vk::ImageLayout::eUndefined, &external);
	u32 held = 0;
	vk::DeviceSize imageBytes = 0;
	if (deadcast::device::h700() && fix.line_length != 0 && fix.line_length % 4 == 0 && imageWidth >= mode.xres)
	{
		// each page's first row where its image can be bound: the driver's alignment (4096 bytes, 300 rows of 640 x 480
		// exactly; an RGSP's 480 rows of 720 are not) a whole number of lines. DEADUI_FB_PAGE_ROWS (tests only): more.
		const vk::MemoryRequirements probe = device.getImageMemoryRequirements(*device.createImageUnique(imageCreateInfo));
		const vk::DeviceSize align = probe.alignment;
		imageBytes = probe.size;
		const u32 rowAlign = align > 1 ? (u32)(align / std::gcd<vk::DeviceSize>(align, fix.line_length)) : 1;
		pageRows = (mode.yres + rowAlign - 1) / rowAlign * rowAlign;
		if (const char *test = getenv("DEADUI_FB_PAGE_ROWS"); test != nullptr && (u32)atoi(test) > pageRows)
			pageRows = ((u32)atoi(test) + rowAlign - 1) / rowAlign * rowAlign;
		const u32 rows = fix.smem_len / fix.line_length;
		held = rows >= mode.yres ? (rows - mode.yres) / pageRows + 1 : 0;
		// the pages fb0 holds in Deadcast's mode (DEADUI_FB_PAGES, tests only: fewer): with room for both, NextUI's two
		// for the pictures and four for the frames; else as many frames as it holds, the pictures borrowing two
		u32 pages = held;
		if (const char *test = getenv("DEADUI_FB_PAGES"); test != nullptr && atoi(test) > 0)
			pages = std::min(pages, (u32)atoi(test));
		const u32 past = (2 * var.yres + rowAlign - 1) / rowAlign * rowAlign;	// NextUI's two
		NOTICE_LOG(RENDERER, "Panel: fb0 %u x %u (virtual %u x %u), %u bytes a line, %u bytes, images at %u bytes: %u pages of %u x %u, %u rows apart%s",
				var.xres, var.yres, var.xres_virtual, var.yres_virtual, fix.line_length, fix.smem_len, (u32)align, held, mode.xres, mode.yres,
				pageRows, pages != held ? ", fewer for this test" : "");
		if (pages >= 6 && past + 3 * pageRows + mode.yres <= rows)
		{
			firstRow = past;
			Pages = 4;
		}
		else
		{
			firstRow = 0;
			Pages = std::min(pages, 4u);
			borrow = true;
		}
	}
	else
		held = fix.line_length != 0 && mode.yres != 0 ? (u32)(fix.smem_len / ((size_t)fix.line_length * mode.yres)) : 0;
	framePages = Pages;
	const u32 rowsUsed = rowOf(Pages - 1) + mode.yres;
	// the last page's image to its end as the driver sizes it (rounded up to its alignment: 2048 bytes past an RGSP's
	// last row)
	const vk::DeviceSize size = std::max((vk::DeviceSize)fix.line_length * rowsUsed, (vk::DeviceSize)fix.line_length * rowOf(Pages - 1) + imageBytes);
	if (fix.line_length % 4 != 0 || imageWidth < mode.xres || Pages < 3 || size > fix.smem_len || mode.yres_virtual < rowsUsed)
	{
		char text[160];
		snprintf(text, sizeof(text), "fb0 has too few pages: %u of %u x %u (%u bytes, %u a line), 3 needed", held, mode.xres, mode.yres,
				fix.smem_len, fix.line_length);
		error = text;
		restoreMode();
		return false;
	}
	FbDmabuf dmabuf{};
	if (ioctl(fd, FBIOGET_DMABUF, &dmabuf) != 0)
	{
		error = std::string("fb0: no dma-buf (") + strerror(errno) + ")";
		return false;
	}
	vk::MemoryFdPropertiesKHR fdProperties = device.getMemoryFdPropertiesKHR(vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT, (int)dmabuf.fd);
	if (fdProperties.memoryTypeBits == 0)
	{
		::close((int)dmabuf.fd);
		error = "fb0's dma-buf: no memory type";
		return false;
	}
	const u32 type = __builtin_ctz(fdProperties.memoryTypeBits);
	vk::ImportMemoryFdInfoKHR import(vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT, (int)dmabuf.fd);	// the memory's once imported
	memory = device.allocateMemoryUnique(vk::MemoryAllocateInfo(size, type, &import));

	for (u32 i = 0; i < Pages; i++)
	{
		images.push_back(device.createImageUnique(imageCreateInfo));
		const vk::SubresourceLayout layout = device.getImageSubresourceLayout(*images.back(), vk::ImageSubresource(vk::ImageAspectFlagBits::eColor, 0, 0));
		const vk::MemoryRequirements req = device.getImageMemoryRequirements(*images.back());
		const vk::DeviceSize offset = (vk::DeviceSize)fix.line_length * rowOf(i);
		if (layout.rowPitch != fix.line_length || layout.offset != 0 || !(req.memoryTypeBits & (1u << type))
				|| offset % req.alignment != 0 || offset + req.size > size)
		{
			char text[200];
			snprintf(text, sizeof(text), "fb0's pages cannot be images: page %u at %llu bytes (%llu aligned), %llu a row (fb0's %u), %llu bytes of %llu",
					i, (unsigned long long)offset, (unsigned long long)req.alignment, (unsigned long long)layout.rowPitch, fix.line_length,
					(unsigned long long)(offset + req.size), (unsigned long long)size);
			error = text;
			images.clear();
			memory.reset();
			restoreMode();
			return false;
		}
		device.bindImageMemory(*images.back(), *memory, offset);
		views.push_back(device.createImageViewUnique(vk::ImageViewCreateInfo(vk::ImageViewCreateFlags(), *images.back(), vk::ImageViewType::e2D,
				format(), vk::ComponentMapping(), vk::ImageSubresourceRange(vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1))));
	}
	under.assign(Pages, Under());
	onScreen = mode;
	onScreen.xoffset = 0;
	onScreen.yoffset = var.yoffset;
	matchGameRate();
	NOTICE_LOG(RENDERER, "Panel: %d x %d on %d x %d, %.2f Hz, fb0 rows %d to %d, %u pages%s", mode.xres, mode.yres, var.xres, var.yres,
			refresh, firstRow, rowsUsed - 1, Pages, borrow ? ", the pictures in two of them" : "");
	// NextUI's mode and picture until something is shown (the start page, then the first frame)
	if (sizeDiffers())
	{
		fb_var_screeninfo v = var;
		ioctl(fd, FBIOPUT_VSCREENINFO, &v);
		show(var, var.yoffset);
		modeAtFrame = true;
	}

	stopping = false;
	queuedCount = shownCount = 0;
	thread = std::thread([this] { showLoop(); });
	return true;
}

// Deadcast: the panel's refresh as close to the game's as its timing allows, so that no frame is skipped or
// shown twice for the difference: 59.945 Hz (525 lines x 6355 cycles of 200 MHz), or 50 Hz (625 x 6400) on a European
// console without VGA. Only on a timing as expected; the panel's own is restored at the end, if the registers still
// hold what was written. The display drivers offer no way to it (DISP_LCD_SET_FPS fails on the Brick).
static constexpr double NtscRate = (double)SH4_MAIN_CLOCK / (525.0 * 6355.0);
static constexpr double PalRate = (double)SH4_MAIN_CLOCK / (625.0 * 6400.0);

// The Brick's panel refreshes at about 60.2 Hz: the DSI controller's frame 788 lines instead of 784, about 0.5%
// slower, or 944 for 50 Hz.
static constexpr uintptr_t DsiBase = 0x06504000;	// DSI0 (the display node's reg)
static constexpr u32 DsiFrameReg = 0x1c;			// VT << 16 | lines shown
static constexpr u32 BrickLines = 784, BrickNtscLines = 788, BrickPalLines = 944;
static constexpr u32 brickFrame(u32 lines) { return (lines << 16) | 768u; }

// The H700's LCD controller (TCON_LCD0) times the panel in dots of the pixel clock: the RG40XXH's 770 x 522
// dots at 24 MHz are 59.71 Hz, a frame skipped every 4.5 s. The dots a line are chosen within a quarter of the
// panel's front porch of fb0's: on the RG40XXH 767 dots a line, 59.944 Hz, one frame in 12 minutes. For 50 Hz the
// lines a frame too, more of them below the picture, by the clock measured at each start: 768 x 625 or 772 x 622 there,
// 822 x 637 on an RG SP (820 x 536).
static constexpr uintptr_t TconBase = 0x06511000;
static constexpr u32 TconLineReg = 0x4c;			// (dots a line - 1) << 16 | back porch and sync - 1
static constexpr u32 TconFrameReg = 0x50;			// lines a frame x 2 << 16 | back porch and sync - 1
static constexpr u32 TconTotal = 0x1fffu << 16;

static volatile u32 *mapRegs(uintptr_t base)
{
	const int fd = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
	if (fd < 0)
		return nullptr;
	void *map = mmap(nullptr, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, base);
	::close(fd);
	return map != MAP_FAILED ? (volatile u32 *)map : nullptr;
}

void Panel::matchGameRate()
{
	const bool brick = deadcast::device::brick();
	rateRegs = mapRegs(brick ? DsiBase : TconBase);
	if (rateRegs == nullptr)
	{
		WARN_LOG(RENDERER, "Panel: the display controller's timing cannot be reached: %s", strerror(errno));
		return;
	}
	if (brick ? !brickTimings() : !h700Timings())
	{
		munmap((void *)rateRegs, 0x1000);
		rateRegs = nullptr;
		return;
	}
	setTiming(Ntsc);
}

bool Panel::brickTimings()
{
	const u32 found = rateRegs[DsiFrameReg / 4];
	// its own, or one of ours left by a run that ended without restoring it
	if (found != brickFrame(BrickLines) && found != brickFrame(BrickNtscLines) && found != brickFrame(BrickPalLines))
	{
		NOTICE_LOG(RENDERER, "Panel: the DSI's frame is %08x, not the Brick's: left as it is", found);
		return false;
	}
	timingRegs = { DsiFrameReg };
	const auto timing = [this](u32 lines) { return Timing { { brickFrame(lines) }, refresh * BrickLines / lines }; };
	const Timing own = timing(BrickLines), ntsc = timing(BrickNtscLines), pal = timing(BrickPalLines);
	timings[Own] = own;
	timings[Ntsc] = ntsc;
	timings[Pal] = pal;
	NOTICE_LOG(RENDERER, "Panel: %u lines a frame (its own %u): about %.2f Hz, %u for 50 Hz games: about %.2f Hz",
			BrickNtscLines, BrickLines, ntsc.hz, BrickPalLines, pal.hz);
	return true;
}

bool Panel::h700Timings()
{
	// fb0's timing is the panel's own, but not always its pixel clock: an RG SP's says 26 MHz (59.156 Hz) and runs at
	// 59.57 Hz. The clock from the rate measured: pans to the page on the screen, each waiting for a vblank (24 of them,
	// 0.4 s; FBIO_WAITFORVSYNC returns at once here).
	const u32 dots = var.xres + var.left_margin + var.right_margin + var.hsync_len;
	const u32 lines = var.yres + var.upper_margin + var.lower_margin + var.vsync_len;
	double measured = 0.0;
	{
		constexpr int Frames = 24;
		bool ok = waitVblank();
		const auto start = std::chrono::steady_clock::now();
		for (int i = 0; ok && i < Frames; i++)
			ok = waitVblank();
		const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
		if (ok && seconds > 0)
			measured = Frames / seconds;
	}
	if (measured < 30.0 || measured > 120.0)
	{
		WARN_LOG(RENDERER, "Panel: its rate not measured (%.2f Hz): left as it is", measured);
		return false;
	}
	// the rate measured is the panel's at the timing it has now: fb0's, or a run's left unrestored
	refresh = (float)measured;
	const u32 lineFound = rateRegs[TconLineReg / 4], frameFound = rateRegs[TconFrameReg / 4];
	const u32 nowDots = ((lineFound >> 16) & 0x1fff) + 1, nowLines = ((frameFound >> 16) & 0x1fff) / 2;
	const double clock = measured * nowDots * nowLines;
	const auto timing = [&](u32 dots, u32 lines) {
		return Timing { { (lineFound & ~TconTotal) | ((dots - 1) << 16), (frameFound & ~TconTotal) | ((lines * 2) << 16) },
				(float)(clock / ((double)dots * lines)), dots, lines };
	};
	// the dots a line by a quarter of the front porch at most and 1% of the line: an RG SP's panel showed no picture
	// at 823 x 527 (60.37 Hz, from a clock taken from fb0), and a steady one at 815 x 536 (59.935 Hz, 5 dots fewer a line)
	// and 822 x 637 (50.002 Hz). Of those as close as the clock's measure can tell (0.01 Hz), the nearest to the panel's.
	const int dotsRange = std::min((int)var.right_margin / 4, (int)dots / 100);
	const auto closest = [&](double rate, bool moreLines) {
		Timing best = timing(dots, lines);
		double bestOff = 1000.0;
		for (int n = 0; n <= 2 * dotsRange; n++)
		{
			const u32 d = dots + (n % 2 != 0 ? (n + 1) / 2 : -(n / 2));
			const Timing t = timing(d, moreLines ? (u32)std::lround(clock / (d * rate)) : lines);
			const double off = std::max(std::abs(t.hz - rate), 0.01);
			if (off < bestOff - 1e-6)
			{
				bestOff = off;
				best = t;
			}
		}
		return best;
	};
	const Timing own = timing(dots, lines);
	Timing ntsc = closest(NtscRate, false), pal = closest(PalRate, true);
	// left as it is unless that comes within 0.05 Hz of the game's rate
	if (std::abs(ntsc.hz - NtscRate) > 0.05)
	{
		NOTICE_LOG(RENDERER, "Panel: %u x %u dots, %.3f Hz measured, left as it is: the game's %.3f Hz is out of reach",
				dots, lines, measured, NtscRate);
		ntsc = own;
	}
	if (std::abs(pal.hz - PalRate) > 0.05 || pal.lines < lines || pal.lines * 2 > (TconTotal >> 16))
	{
		WARN_LOG(RENDERER, "Panel: %u x %u dots, %.3f Hz measured: 50 Hz is out of reach", dots, lines, measured);
		pal = ntsc;
	}
	// its own, or one of ours left by a run that ended without restoring it
	const auto found = [&](const Timing& t) { return t.values[0] == lineFound && t.values[1] == frameFound; };
	if (!found(own) && !found(ntsc) && !found(pal))
	{
		WARN_LOG(RENDERER, "Panel: the LCD controller's timing (%08x %08x) is not fb0's %u x %u dots: the panel's rate "
				"left as it is", lineFound, frameFound, dots, lines);
		return false;
	}
	timingRegs = { TconLineReg, TconFrameReg };
	timings[Own] = own;
	timings[Ntsc] = ntsc;
	timings[Pal] = pal;
	NOTICE_LOG(RENDERER, "Panel: %u x %u dots a frame (fb0's %u x %u, %.3f Hz measured, %.0f kHz): %.4f Hz, the game's %.4f Hz; "
			"%u x %u for 50 Hz games: %.4f Hz", ntsc.dots, ntsc.lines, dots, lines, measured, clock / 1000.0, ntsc.hz, NtscRate,
			pal.dots, pal.lines, pal.hz);
	return true;
}

void Panel::setTiming(Rate rate)
{
	for (size_t i = 0; i < timingRegs.size(); i++)
		rateRegs[timingRegs[i] / 4] = timings[rate].values[i];
	rateNow = rate;
	refresh = timings[rate].hz;
}

// the page on the screen again: back at the next vblank
bool Panel::waitVblank()
{
	fb_var_screeninfo v = onScreen;
	return ioctl(fd, FBIOPAN_DISPLAY, &v) == 0;
}

// Before a frame is shown: the panel at the game's rate. Set at a vblank: in mid-picture it shows as a black bar.
void Panel::followGameRate()
{
	const u32 cycles = spgFrameCycles.load(std::memory_order_relaxed);
	if (rateRegs == nullptr || cycles == 0)
		return;
	// 240p and 288p run a little off these; anything else is a mode half set
	const double hz = (double)SH4_MAIN_CLOCK / cycles;
	const Rate wanted = std::abs(hz - PalRate) < 1.0 ? Pal : std::abs(hz - NtscRate) < 1.0 ? Ntsc : rateNow;
	if (wanted == rateNow)
		return;
	waitVblank();
	setTiming(wanted);
	shownAt = 0.0;
	NOTICE_LOG(RENDERER, "Panel: %.4f Hz for the game's %.4f Hz", refresh, hz);
}

void Panel::restoreRate()
{
	if (rateRegs == nullptr)
		return;
	bool ours = true;
	for (size_t i = 0; i < timingRegs.size(); i++)
		ours = ours && rateRegs[timingRegs[i] / 4] == timings[rateNow].values[i];
	if (ours)
	{
		waitVblank();
		setTiming(Own);
	}
	munmap((void *)rateRegs, 0x1000);
	rateRegs = nullptr;
}

void Panel::term()
{
	if (shotThread.joinable())
		shotThread.join();
	if (thread.joinable())
	{
		{
			std::lock_guard<std::mutex> lock(mutex);
			stopping = true;
		}
		changed.notify_all();
		thread.join();
	}
	restoreRate();
	views.clear();
	images.clear();
	if (fd >= 0)
	{
		restoreMode();		// NextUI's mode and page again
		if (mapped != nullptr)
			munmap(mapped, mappedSize);
		mapped = nullptr;
		::close(fd);
		fd = -1;
	}
	memory.reset();
}

void Panel::waitWritable(u32 page)
{
	std::unique_lock<std::mutex> lock(mutex);
	changed.wait(lock, [this, page] { return queuedCount - shownCount < 2 && heldPage != (int)page; });
}

void Panel::queue(u32 page, vk::Fence fence, int source, int interval)
{
	{
		std::lock_guard<std::mutex> lock(mutex);
		frames.push_back({ page, fence, source, interval });
		queuedCount++;
	}
	changed.notify_all();
}

void Panel::drain()
{
	std::unique_lock<std::mutex> lock(mutex);
	changed.wait(lock, [this] { return shownCount == queuedCount; });
}

void Panel::showLoop()
{
	ThreadName _("deadcast-panel");
	std::unique_lock<std::mutex> lock(mutex);
	while (true)
	{
		changed.wait(lock, [this] { return stopping || !frames.empty(); });
		if (frames.empty())
			break;
		Frame frame = frames.front();
		lock.unlock();
		vk::Result res = device.waitForFences(frame.fence, true, UINT64_MAX);
		if (res != vk::Result::eSuccess)
			WARN_LOG(RENDERER, "Panel: waitForFences failed %d", (int)res);
		drawCorners(frame.page, frame.source);
		followGameRate();
		if (frame.interval > 1)
		{
			lock.lock();
			const bool more = frames.size() > 1;
			lock.unlock();
			hold(frame.interval, more);
		}
		if (modeAtFrame.exchange(false))
			frameMode(frame.page);
		pan(frame.page);
		shownNow();
		perfShown();
		shownPage = (int)frame.page;
		lock.lock();
		frames.pop_front();
		shownCount++;
		changed.notify_all();
	}
}

static double nowUs()
{
	return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Before a frame of a game that draws every other vblank is shown: the one on the screen stays its two refreshes, however
// unevenly they are finished. more: another frame waits behind this one.
void Panel::hold(int interval, bool more)
{
	const double period = 1e6 / refresh;
	const double now = nowUs();
	// the audio about to run out, as for frame skip (ta_ctx.cpp): the game gets to catch up
	if (shownAt == 0.0 || (more && audioFillPermille.load(std::memory_order_relaxed) < 333))
	{
		spareFrames = 0;
		return;
	}
	// A late frame puts all after it a refresh later. Once every one of the last spareWindow could have been shown a
	// refresh sooner, with a quarter of one to spare, they are again. The window doubles with each late frame (over a
	// second late is a load, and does not count).
	const double spare = shownAt + (interval - 1) * period - now;
	if (spare < -period)
	{
		if (spare > -1e6)
			spareWindow = std::min(spareWindow * 2, 1600);
		spareFrames = 0;
		return;
	}
	spareLeast = spareFrames == 0 ? spare : std::min(spareLeast, spare);
	if (++spareFrames >= spareWindow)
	{
		spareFrames = 0;
		if (spareLeast > period / 4)
			interval--;
	}
	for (int i = (int)((now - shownAt) / period); i < interval - 1; i++)
		waitVblank();
}

// After a frame's pan: the vblank it came with. The thread can wake late, never early: the earliest time seen counts
void Panel::shownNow()
{
	const double period = 1e6 / refresh;
	const double now = nowUs();
	const double refreshes = std::round((now - shownAt) / period);
	shownAt = shownAt == 0.0 || refreshes > 1000.0 ? now : std::min(now, shownAt + refreshes * period + period * 0.002);
}

void Panel::setCorners(std::vector<GraphicsContext::Corner> pictures)
{
	if (mapped == nullptr && !pictures.empty())
		ERROR_LOG(RENDERER, "Panel: fb0 is not mapped: no counter or messages on the screen");
	std::vector<u32> pixels;
	std::vector<CornerRun> runs;
	for (const GraphicsContext::Corner& corner : pictures)
	{
		const int top = (int)mode.yres - corner.bottom - corner.height;
		if (top < 0 || corner.width > (int)mode.xres)
			continue;
		for (int y = 0; y < corner.height; y++)
		{
			const u32 *row = &corner.pixels[(size_t)y * corner.width];
			for (int x = 0; x < corner.width; )
			{
				if ((row[x] & 0xffffff) == 0x202020)
				{
					x++;
					continue;
				}
				int end = x;
				while (end < corner.width && (row[end] & 0xffffff) != 0x202020)
					end++;
				runs.push_back({ (size_t)lineLength * (top + y) + (size_t)x * 4, (u32)pixels.size(), (u32)(end - x) });
				pixels.insert(pixels.end(), row + x, row + end);
				x = end;
			}
		}
	}
	std::lock_guard<std::mutex> lock(cornersMutex);
	cornerPixels = std::move(pixels);
	cornerRuns = std::move(runs);
}

u64 Panel::framesShown()
{
	std::lock_guard<std::mutex> lock(mutex);
	return shownCount;
}

// the frame's fence has signalled and nothing shows this page yet
void Panel::drawCorners(u32 page, int source)
{
	std::lock_guard<std::mutex> lock(cornersMutex);
	if (mapped == nullptr)
		return;
	u8 *start = mapped + (size_t)lineLength * rowOf(page);
	if (source >= 0)
	{
		// a copy of page source, made after its frame was queued: with the corners drawn on that page or not,
		// its pixels under them go back (the source frame was shown before this one, so they are kept by now)
		const Under& from = under[source];
		for (const CornerRun& run : from.runs)
			memcpy(start + run.offset, &from.pixels[run.source], (size_t)run.count * 4);
	}
	if (source != Drawn)
	{
		// the frame has no copy of its own (Direct): its pixels under the corners kept for a copy of it shown again
		Under& kept = under[page];
		kept.runs = cornerRuns;
		kept.pixels.resize(cornerPixels.size());
		for (const CornerRun& run : cornerRuns)
			memcpy(&kept.pixels[run.source], start + run.offset, (size_t)run.count * 4);
	}
	for (const CornerRun& run : cornerRuns)
		memcpy(start + run.offset, &cornerPixels[run.source], (size_t)run.count * 4);
}

bool Panel::readShown(std::vector<u8>& rgb, int& width, int& height)
{
	const int page = shownPage;
	if (fd < 0 || page < 0)
		return false;
	const vk::Rect2D r = picture();
	width = (int)r.extent.width;
	height = (int)r.extent.height;
	return readPage(page, rgb);
}

bool Panel::saveShown(const std::string& path)
{
	if (fd < 0 || shotBusy.exchange(true))
		return false;
	if (shotThread.joinable())
		shotThread.join();
	int page;
	{
		// a page on the screen is not being drawn into, and once held, is not until read: shownPage is
		// stored before the frame after it counts as shown (showLoop), so the one read here is still
		// on the screen, and waitWritable has not let it be drawn into
		std::lock_guard<std::mutex> lock(mutex);
		page = shownPage;
		heldPage = page;
	}
	if (page < 0)
	{
		std::lock_guard<std::mutex> lock(mutex);
		heldPage = -1;
		shotBusy = false;
		return false;
	}
	shotThread = std::thread([this, path, page] {
		ThreadName _("deadcast-shot");
		std::vector<u8> rgb;
		const bool read = readPage(page, rgb);
		{
			std::lock_guard<std::mutex> lock(mutex);
			heldPage = -1;
		}
		changed.notify_all();
		FILE *f = read ? fopen(path.c_str(), "wb") : nullptr;
		if (f != nullptr)
		{
			fprintf(f, "P6\n%u %u\n255\n", picture().extent.width, picture().extent.height);
			fwrite(rgb.data(), 1, rgb.size(), f);
			fclose(f);
		}
		else
			ERROR_LOG(RENDERER, "Panel: shot %s not written: %s", path.c_str(), read ? strerror(errno) : "fb0 not read");
		shotBusy = false;
	});
	return true;
}

// the 4:3 picture in the screen's middle: all of a 4:3 screen, 640 x 480 of an RG SP's 720 x 480
vk::Rect2D Panel::picture() const
{
	const u32 width = std::min(mode.xres, mode.yres * 4 / 3), height = std::min(mode.yres, mode.xres * 3 / 4);
	return { { (int)(mode.xres - width) / 2, (int)(mode.yres - height) / 2 }, { width, height } };
}

bool Panel::readPage(int page, std::vector<u8>& rgb) const
{
	const vk::Rect2D r = picture();
	const int width = (int)r.extent.width;
	const int height = (int)r.extent.height;
	std::vector<u8> row(lineLength);
	rgb.resize((size_t)width * height * 3);
	for (int y = 0; y < height; y++)
	{
		const off_t offset = (off_t)lineLength * (rowOf(page) + r.offset.y + y) + (off_t)r.offset.x * 4;
		if (mapped != nullptr)
			memcpy(row.data(), mapped + offset, (size_t)width * 4);
		else if (pread(fd, row.data(), (size_t)width * 4, offset) != (ssize_t)width * 4)
			return false;
		u8 *out = &rgb[(size_t)y * width * 3];
		for (int x = 0; x < width; x++)
		{
			out[x * 3] = row[x * 4 + 2];
			out[x * 3 + 1] = row[x * 4 + 1];
			out[x * 3 + 2] = row[x * 4];
		}
	}
	return true;
}

bool Panel::beginPictures(int& width, int& height)
{
	if (fd < 0 || nativeLine < var.xres * 4)
		return false;
	drain();
	// the Brick: past our pages, and past the one NextUI showed last (shown again at the end). An H700: NextUI's
	// two, else (borrow) two frame pages other than the one on the screen, from the last while there is none yet (the
	// first frames go to the first)
	if (borrow)
	{
		const int shown = shownPage;
		u32 n = 0;
		for (int p = (int)framePages - 1; p >= 0 && n < 2; p--)
			if (p != shown)
				pictureRows[n++] = rowOf((u32)p);
		picturePage = 0;
		pictures = true;
		pictureMode = false;
		// fb0 still in NextUI's mode (no frame yet): Deadcast's with the first picture
		pictureNeedsMode = modeAtFrame.exchange(false) && sizeDiffers();
		width = mode.xres;
		height = mode.yres;
		return true;
	}
	u32 row = 0;
	if (deadcast::device::brick())
	{
		const u64 ours = (u64)lineLength * (rowOf(pages() - 1) + mode.yres);
		row = (u32)((ours + nativeLine - 1) / nativeLine);
		if (row < var.yoffset + var.yres && row + 2 * var.yres > var.yoffset)
			row = var.yoffset + var.yres;
	}
	if (row + 2 * var.yres > var.yres_virtual)
	{
		WARN_LOG(RENDERER, "Panel: no room in fb0 for pictures");
		return false;
	}
	pictureRows[0] = row;
	pictureRows[1] = row + var.yres;
	picturePage = 0;
	pictures = true;
	// still in NextUI's mode if no frame came after the last ones
	pictureMode = modeAtFrame.exchange(false);
	width = var.xres;
	height = var.yres;
	return true;
}

void Panel::showPicture(const u32 *bgra)
{
	if (!pictures)
		return;
	// in NextUI's mode, or Deadcast's in borrowed frame pages
	const fb_var_screeninfo& in = borrow ? mode : var;
	const u32 line = borrow ? lineLength : nativeLine;
	const u32 row = pictureRows[picturePage];
	const size_t rowBytes = (size_t)in.xres * 4;
	if (mapped != nullptr)
	{
		for (u32 y = 0; y < in.yres; y++)
			memcpy(mapped + (size_t)line * (row + y), bgra + (size_t)y * in.xres, rowBytes);
		// all of it in memory before the display is pointed at it
		__asm__ volatile("dsb st" ::: "memory");
	}
	else if (rowBytes == line)
	{
		if (pwrite(fd, bgra, rowBytes * in.yres, (off_t)line * row) != (ssize_t)(rowBytes * in.yres))
			WARN_LOG(RENDERER, "Panel: picture not written: %s", strerror(errno));
	}
	else
	{
		for (u32 y = 0; y < in.yres; y++)
			if (pwrite(fd, bgra + (size_t)y * in.xres, rowBytes, (off_t)line * (row + y)) != (ssize_t)rowBytes)
			{
				WARN_LOG(RENDERER, "Panel: picture not written: %s", strerror(errno));
				break;
			}
	}
	fb_var_screeninfo v = in;
	v.xoffset = 0;
	v.yoffset = row;
	if (borrow)
	{
		// Deadcast's mode, at this page, if fb0 is still in NextUI's
		if (pictureNeedsMode && ioctl(fd, FBIOPUT_VSCREENINFO, &v) != 0)
			WARN_LOG(RENDERER, "Panel: fb0 not in Deadcast's mode for pictures: %s", strerror(errno));
		pictureNeedsMode = false;
		show(in, row);
		picturePage ^= 1;
		return;
	}
	// the first: NextUI's mode, already at this page
	if (!pictureMode && sizeDiffers() && ioctl(fd, FBIOPUT_VSCREENINFO, &v) != 0)
		WARN_LOG(RENDERER, "Panel: fb0 not in its own mode for pictures: %s", strerror(errno));
	pictureMode = true;
	show(var, row);
	picturePage ^= 1;
}

void Panel::endPictures(GraphicsContext::AfterPictures after)
{
	if (!pictures)
		return;
	pictures = false;
	if (borrow)
	{
		if (after == GraphicsContext::AfterPictures::Stay)
		{
			// NextUI's page, shown again as Deadcast ends: the last picture there where the two modes are alike, else black
			u8 *const to = mapped != nullptr ? mapped + (size_t)nativeLine * var.yoffset : nullptr;
			if (to != nullptr && !sizeDiffers() && nativeLine == lineLength)
				memmove(to, mapped + (size_t)lineLength * pictureRows[picturePage ^ 1], (size_t)nativeLine * var.yres);
			else if (to != nullptr)
				memset(to, 0, (size_t)nativeLine * var.yres);
			if (to != nullptr)
				__asm__ volatile("dsb st" ::: "memory");
			return;
		}
		// no picture shown: still NextUI's mode, Deadcast's with the next frame
		if (pictureNeedsMode)
			modeAtFrame = true;
		pictureNeedsMode = false;
		// the last frame again, in the page the pictures left alone; else the next frame pans to its own
		const int page = shownPage;
		if (after == GraphicsContext::AfterPictures::LastFrame && page >= 0)
			pan(page);
		return;
	}
	if (after == GraphicsContext::AfterPictures::Stay && pictureMode)
	{
		// the last picture into NextUI's page too, so that it stays up through the return to NextUI's
		// mode and page as Deadcast ends (a core switch's start page, a quit's last picture)
		const u32 from = pictureRows[picturePage ^ 1];
		const size_t bytes = (size_t)nativeLine * var.yres;
		if (mapped != nullptr)
		{
			memmove(mapped + (size_t)nativeLine * var.yoffset, mapped + (size_t)nativeLine * from, bytes);
			__asm__ volatile("dsb st" ::: "memory");
		}
		else
		{
			std::vector<u8> rows(bytes);
			if (pread(fd, rows.data(), bytes, (off_t)nativeLine * from) != (ssize_t)bytes
					|| pwrite(fd, rows.data(), bytes, (off_t)nativeLine * var.yoffset) != (ssize_t)bytes)
				WARN_LOG(RENDERER, "Panel: the last picture not kept: %s", strerror(errno));
		}
	}
	if (after == GraphicsContext::AfterPictures::Stay || !pictureMode)
		return;
	pictureMode = false;
	const int page = shownPage;
	if (after == GraphicsContext::AfterPictures::NextFrame || page < 0)
	{
		// the pictures stay up until the next frame (the first, if none yet)
		modeAtFrame = true;
		return;
	}
	frameMode(page);
	pan(page);
}

// Deadcast's mode again (from the pictures'), at page
void Panel::frameMode(u32 page)
{
	fb_var_screeninfo v = mode;
	v.xoffset = 0;
	v.yoffset = rowOf(page);
	fb_fix_screeninfo fix{};
	if (sizeDiffers()
			&& (ioctl(fd, FBIOPUT_VSCREENINFO, &v) != 0 || ioctl(fd, FBIOGET_FSCREENINFO, &fix) != 0 || fix.line_length != lineLength))
		WARN_LOG(RENDERER, "Panel: fb0 not in Deadcast's mode again");
}

void Panel::restoreMode()
{
	if (sizeDiffers() || mode.yres_virtual != var.yres_virtual)
	{
		fb_var_screeninfo v = var;
		ioctl(fd, FBIOPUT_VSCREENINFO, &v);
		mode = var;
	}
	fb_var_screeninfo v = var;
	ioctl(fd, FBIOPAN_DISPLAY, &v);
}

void Panel::pan(u32 page)
{
	show(mode, rowOf(page));
}

// fb0 at row, in the mode it is in: back at the next vblank
void Panel::show(const fb_var_screeninfo& in, u32 row)
{
	onScreen = in;
	onScreen.xoffset = 0;
	onScreen.yoffset = row;
	if (!waitVblank())
	{
		static bool told;
		if (!told)
			WARN_LOG(RENDERER, "Panel: FBIOPAN_DISPLAY failed: %s", strerror(errno));
		told = true;
	}
}
