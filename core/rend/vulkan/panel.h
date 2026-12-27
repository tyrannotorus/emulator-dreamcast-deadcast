// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright 2026 tyrannotorus, from Deadcast (built on Flycast): https://github.com/tyrannotorus/emulator-dreamcast-deadcast
//
// Deadcast: the screen of the Brick and of the H700 handhelds. VK_KHR_display tears on the Brick and the H700 has
// no DRM at all, so Vulkan renders straight into /dev/fb0: its memory is imported as a dma-buf (Allwinner's
// FBIOGET_DMABUF, on both) and its pages from firstPage() on are linear BGRA8 render targets. A thread pans to
// each frame once its fence signals (FBIOPAN_DISPLAY waits for the vblank). Frames are 640 x 480, with fb0 set
// to that mode and the display engine scaling it to the panel, which cuts memory traffic. NextUI's mode and
// page are restored at the end.
#pragma once
#include "vulkan.h"
#include "wsi/context.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <linux/fb.h>

class Panel
{
public:
	// Deadcast: one on the screen, up to two waiting for their vblank (waitWritable), the rest being drawn:
	// 5 on the Brick; on an H700 4 where fb0 holds six pages (NextUI's two left for the pictures), else as many as
	// it holds, 3 at least, the pictures then borrowing two of them. Known once init has run.
	static u32 pages();

	~Panel() { term(); }
	// false, with the reason in error, without fb0 or its import
	bool init(vk::PhysicalDevice physicalDevice, vk::Device device, std::string& error);
	void term();

	vk::Extent2D extent() const { return { mode.xres, mode.yres }; }
	static constexpr vk::Format format() { return vk::Format::eB8G8R8A8Unorm; }
	vk::ImageView view(u32 page) const { return *views[page]; }
	vk::Image image(u32 page) const { return *images[page]; }
	float refreshRate() const { return refresh; }

	// before a frame is recorded into page: until it may be written (off the screen) and at most one
	// frame waits to be shown
	void waitWritable(u32 page);
	// the frame recorded into page, submitted with fence: shown once the fence has signalled. Its source: a frame
	// drawn into the page from an image of its own (Drawn), drawn straight into it (Direct: the pixels under the
	// corners are kept, so that a copy of the page can be shown clean), or a copy of another page (>= 0: that page's
	// kept pixels go back first)
	static constexpr int Drawn = -2;
	static constexpr int Direct = -1;
	// interval: the refreshes the frame before it stays on the screen, at least
	void queue(u32 page, vk::Fence fence, int source = Drawn, int interval = 1);
	// until every frame queued is shown
	void drain();
	// Deadcast: the frame on the screen as RGB rows, read back from fb0
	bool readShown(std::vector<u8>& rgb, int& width, int& height);
	// Deadcast: DEADCAST_SHOTS (spg.cpp): the frame on the screen written to path (PPM) by a thread of its own, so
	// that the bench's shots cost the frames nothing (fb0 is read uncached: ~20 ms on the render thread, a frame
	// skipped); its page is not drawn into until read (waitWritable). False while the last shot is being written
	bool saveShown(const std::string& path);

	// Deadcast: CPU-drawn pictures (the menu, the start page) between frames, at the panel's native size:
	// fb0 in NextUI's mode, two pages of their own after ours, written then shown in turn.
	// endPictures restores Deadcast's mode with its last frame (LastFrame), or with the next one (NextFrame,
	// LastFrame without one yet); Stay leaves the last picture up, in NextUI's page too (through Deadcast's
	// end).
	bool beginPictures(int& width, int& height);
	void showPicture(const u32 *bgra);
	void endPictures(GraphicsContext::AfterPictures after);

	// Deadcast: copied onto every frame once it is drawn, just before it is shown (GraphicsContext::setCorners)
	void setCorners(std::vector<GraphicsContext::Corner> corners);
	u64 framesShown();

private:
	void showLoop();
	void drawCorners(u32 page, int source);
	void frameMode(u32 page);
	void pan(u32 page);
	void restoreMode();
	// fb0's size differs in NextUI's mode and Deadcast's (the Brick's): pictures need NextUI's
	bool sizeDiffers() const { return mode.xres != var.xres || mode.yres != var.yres; }
	void show(const fb_var_screeninfo& in, u32 row);
	bool waitVblank();
	// the panel's own refresh, and the two of games
	enum Rate { Own, Ntsc, Pal };
	void matchGameRate();
	bool brickTimings();
	bool h700Timings();
	void setTiming(Rate rate);
	void followGameRate();
	void hold(int interval, bool more);
	void shownNow();
	void restoreRate();
	bool readPage(int page, std::vector<u8>& rgb) const;
	vk::Rect2D picture() const;

	vk::Device device;
	int fd = -1;
	// Deadcast: fb0 mapped uncached, as the display reads it: write() and read() go through a cached
	// kernel mapping, which left parts of pictures stale on the screen
	u8 *mapped = nullptr;
	size_t mappedSize = 0;
	fb_var_screeninfo var{};		// as found: NextUI's mode and page
	fb_var_screeninfo mode{};		// Deadcast's
	fb_var_screeninfo onScreen{};	// the one fb0 is in, at the page on the screen
	u32 firstRow = 0;				// the first page's
	// from one page's first row to the next's: a page's height, more where a page's bytes are not a multiple of the
	// alignment the driver binds images at (an RGSP's 720 x 480 lines: 512 rows)
	u32 pageRows = 0;
	u32 rowOf(u32 page) const { return firstRow + page * pageRows; }
	u32 lineLength = 0;				// fb0's, in bytes
	std::atomic<int> shownPage { -1 };	// the page panned to last
	u32 nativeLine = 0;				// fb0's line, in bytes, in NextUI's mode
	u32 pictureRows[2] = {};		// the two picture pages', in NextUI's mode (in Deadcast's when borrowed)
	u32 picturePage = 0;			// the one written next
	// an H700 whose fb0 holds too few pages for both: the pictures in two frame pages, not the one on the screen,
	// drawn in Deadcast's mode
	bool borrow = false;
	bool pictureNeedsMode = false;	// borrowed: fb0 still in NextUI's mode, Deadcast's with the first picture
	static u32 framePages;
	bool pictures = false;			// between beginPictures and endPictures
	bool pictureMode = false;		// fb0 in NextUI's mode for them
	std::atomic<bool> modeAtFrame { false };	// back to Deadcast's mode with the next frame shown
	float refresh = 60.f;
	// the display controller's timing registers (null: not reached, or not as expected) and what each rate puts in them
	struct Timing
	{
		std::array<u32, 2> values;
		float hz;
		u32 dots;		// a line and lines a frame, on an H700
		u32 lines;
	};
	volatile u32 *rateRegs = nullptr;
	std::vector<u32> timingRegs;	// their offsets
	std::array<Timing, 3> timings{};
	Rate rateNow = Own;
	vk::UniqueDeviceMemory memory;
	std::vector<vk::UniqueImage> images;
	std::vector<vk::UniqueImageView> views;

	struct Frame
	{
		u32 page;
		vk::Fence fence;
		int source;
		int interval;
	};
	// the show thread's (hold), in microseconds
	double shownAt = 0.0;			// the vblank the frame on the screen came with
	double spareLeast = 0.0;		// the least a frame came early by, of the last spareFrames
	int spareFrames = 0;
	int spareWindow = 100;			// frames between two looks at it
	std::thread thread;
	std::mutex mutex;
	std::condition_variable changed;
	std::deque<Frame> frames;		// queued, not shown yet
	u64 queuedCount = 0;
	u64 shownCount = 0;
	bool stopping = false;
	int heldPage = -1;				// being read by the shot thread (saveShown)
	std::thread shotThread;
	std::atomic<bool> shotBusy { false };
	std::mutex cornersMutex;
	// the pictures as runs of text pixels, worked out when they change
	struct CornerRun
	{
		size_t offset;	// in a page, in bytes
		u32 source;		// in cornerPixels
		u32 count;
	};
	std::vector<u32> cornerPixels;
	std::vector<CornerRun> cornerRuns;
	// Deadcast: per page drawn straight into (Direct, or a copy), the corners' runs and the frame's pixels under them
	struct Under
	{
		std::vector<CornerRun> runs;
		std::vector<u32> pixels;
	};
	std::vector<Under> under;
};
