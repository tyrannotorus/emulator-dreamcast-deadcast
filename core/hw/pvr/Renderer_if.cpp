#include "Renderer_if.h"
#include <atomic>
#include "spg.h"
#include "rend/texconv.h"
#include "rend/transform_matrix.h"
#include "cfg/option.h"
#include "emulator.h"
#include "serialize.h"
#include "hw/holly/holly_intc.h"
#include "hw/sh4/sh4_if.h"
#include "hw/sh4/sh4_core.h"
#include "hw/sh4/sh4_sched.h"
#include "profiler/fc_profiler.h"
#include "network/ggpo.h"

#include "oslib/oslib.h"
#include "deadcast/profiler.h"
#include <condition_variable>
#include <mutex>
#include <deque>
#include <thread>

#ifdef LIBRETRO
void retro_rend_present();
void retro_resize_renderer(int w, int h, float aspectRatio);
#endif

u32 FrameCount=1;

Renderer* renderer;

static cResetEvent renderEnd;

// Deadcast: with a renderer that parses off its thread (parsesOffThread), a queued frame's TA data is
// parsed on a thread of its own at once, and the render thread only fetches textures and draws
// (render()). The queue slot is freed before drawing, so the next frame is parsed meanwhile and the
// emulation goes on without waiting. A render to texture copied back to VRAM (RenderToTextureBuffer)
// still waits until drawn.
namespace parsing
{
static std::thread thread;
static std::mutex mutex;
static std::condition_variable changed;
static TA_context *queued;	// to parse, or being parsed
static bool stopping;
}

static void parseLoop()
{
	ThreadName _("deadcast-parse");
	profilerStartThread("deadcast-parse");
	std::unique_lock<std::mutex> lock(parsing::mutex);
	while (true)
	{
		parsing::changed.wait(lock, [] { return parsing::queued != nullptr || parsing::stopping; });
		if (parsing::stopping)
			break;
		TA_context *ctx = parsing::queued;
		lock.unlock();
		bool parsed = true;
		try {
			renderer->Parse(ctx);
		} catch (...) {
			// parsed again on the renderer's thread, where the error shows
			parsed = false;
		}
		ctx->parsed = parsed;
		lock.lock();
		parsing::queued = nullptr;
		parsing::changed.notify_all();
	}
}

// the emulation thread: a frame queued for rendering
static void parseQueued(TA_context *ctx)
{
	if (renderer == nullptr || !renderer->parsesOffThread())
		return;
	std::lock_guard<std::mutex> lock(parsing::mutex);
	if (!parsing::thread.joinable())
	{
		parsing::stopping = false;
		parsing::thread = std::thread(parseLoop);
	}
	parsing::queued = ctx;
	parsing::changed.notify_all();
	if ((!ctx->rend.isRTT || !config::RenderToTextureBuffer) && !config::EmulateFramebuffer)
	{
		ctx->endSignaled = true;
		renderEnd.Set();
	}
}

// until the parse thread is done with whatever it has
static void parseWait()
{
	std::unique_lock<std::mutex> lock(parsing::mutex);
	parsing::changed.wait(lock, [] { return parsing::queued == nullptr; });
}

static void parseStop()
{
	{
		std::lock_guard<std::mutex> lock(parsing::mutex);
		if (!parsing::thread.joinable())
			return;
		parsing::stopping = true;
	}
	parsing::changed.notify_all();
	parsing::thread.join();
	parsing::queued = nullptr;
}
u32 fb_w_cur = 1;
static cResetEvent vramRollback;

// direct framebuffer write detection
static bool render_called = false;
u32 fb_watch_addr_start;
u32 fb_watch_addr_end;
bool fb_dirty;

static bool pend_rend;
static bool rendererEnabled = true;

static bool presented;
// Deadcast: dumps a frame's polygons, one per line (list, texture and format, blending, shading, depth,
// culling, PCW, vertex positions, depths (1/w) and colors), to debug rendering (DEADCAST_DUMP_POLYS, spg.cpp)
static std::atomic<int> polyDumpAt { -1 };

void rend_dumpPolysAt(int seconds) {
	polyDumpAt = seconds;
}

static void dumpPolys(rend_context& rc, const std::string& path)
{
	FILE *f = fopen(path.c_str(), "w");
	if (f == nullptr)
		return;
	auto dumpList = [&](const char *name, std::vector<PolyParam>& list) {
		for (size_t i = 0; i < list.size(); i++)
		{
			const PolyParam& pp = list[i];
			float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f, z0 = 1e9f, z1 = -1e9f;
			int a0 = 255, a1 = 0;
			int c0[3] = { 255, 255, 255 }, c1[3] = { 0, 0, 0 };
			for (u32 j = 0; j < pp.count; j++)
			{
				u32 v = rc.idx[pp.first + j];
				if (v == (u32)-1 || v >= rc.verts.size())
					continue;
				const Vertex& vt = rc.verts[v];
				x0 = std::min(x0, vt.x); x1 = std::max(x1, vt.x);
				y0 = std::min(y0, vt.y); y1 = std::max(y1, vt.y);
				z0 = std::min(z0, vt.z); z1 = std::max(z1, vt.z);
				a0 = std::min(a0, (int)vt.col[3]); a1 = std::max(a1, (int)vt.col[3]);
				for (int k = 0; k < 3; k++) {
					c0[k] = std::min(c0[k], (int)vt.col[k]);
					c1[k] = std::max(c1[k], (int)vt.col[k]);
				}
			}
			fprintf(f, "%s %zu n %u tex %d addr %06x fmt %u vq %u mip %u | src %u dst %u ua %u ita %u shad %u fog %u filt %u clamp %u%u flip %u%u"
					" | depth %u cull %u zwd %u | off %u gour %u coltype %u vol %u shadow %u | x %.0f-%.0f y %.0f-%.0f z %.7g-%.7g alpha %d-%d rgb %d,%d,%d-%d,%d,%d solid %d\n",
				name, i, pp.count, pp.pcw.Texture, pp.tcw.TexAddr << 3, pp.tcw.PixelFmt, pp.tcw.VQ_Comp, pp.tcw.MipMapped,
				pp.tsp.SrcInstr, pp.tsp.DstInstr, pp.tsp.UseAlpha, pp.tsp.IgnoreTexA, pp.tsp.ShadInstr, pp.tsp.FogCtrl, pp.tsp.FilterMode,
				pp.tsp.ClampU, pp.tsp.ClampV, pp.tsp.FlipU, pp.tsp.FlipV,
				pp.isp.DepthMode, pp.isp.CullMode, pp.isp.ZWriteDis,
				pp.pcw.Offset, pp.pcw.Gouraud, pp.pcw.Col_Type, pp.pcw.Volume, pp.pcw.Shadow,
				x0, x1, y0, y1, z0, z1, a0, a1, c0[0], c0[1], c0[2], c1[0], c1[1], c1[2],
				pp.writesSolidDepth() ? 2 : pp.solidDepth);
		}
	};
	for (size_t i = 0; i < rc.render_passes.size(); i++)
		fprintf(f, "PASS %zu autosort %d op %u pt %u tr %u mvo %u mvo_tr %u\n", i, (int)rc.render_passes[i].autosort,
				rc.render_passes[i].op_count, rc.render_passes[i].pt_count, rc.render_passes[i].tr_count,
				rc.render_passes[i].mvo_count, rc.render_passes[i].mvo_tr_count);
	dumpList("OP", rc.global_param_op);
	dumpList("PT", rc.global_param_pt);
	dumpList("TR", rc.global_param_tr);
	// the modifier volumes: mode 0 a part, 1 inclusion, 2 exclusion; first and n in triangles
	auto dumpVolumes = [&](const char *name, const std::vector<ModifierVolumeParam>& list) {
		for (size_t i = 0; i < list.size(); i++)
		{
			const ModifierVolumeParam& mv = list[i];
			float lo[3] = { 1e9f, 1e9f, 1e9f }, hi[3] = { -1e9f, -1e9f, -1e9f };
			for (u32 t = mv.first; t < mv.first + mv.count && t < rc.modtrig.size(); t++)
			{
				const ModTriangle& tri = rc.modtrig[t];
				const float v[3][3] = { { tri.x0, tri.y0, tri.z0 }, { tri.x1, tri.y1, tri.z1 }, { tri.x2, tri.y2, tri.z2 } };
				for (const auto& p : v)
					for (int k = 0; k < 3; k++) {
						lo[k] = std::min(lo[k], p[k]);
						hi[k] = std::max(hi[k], p[k]);
					}
			}
			fprintf(f, "%s %zu first %u n %u mode %u last %u cull %u | x %.1f-%.1f y %.1f-%.1f z %.7g-%.7g\n", name, i,
					mv.first, mv.count, mv.isp.DepthMode, mv.isp.VolumeLast, mv.isp.CullMode,
					lo[0], hi[0], lo[1], hi[1], lo[2], hi[2]);
		}
	};
	dumpVolumes("MVO", rc.global_param_mvo);
	dumpVolumes("MVT", rc.global_param_mvo_tr);
	fclose(f);

	// the vertices, in <path>.bin: per polygon 8 words (list 0 OP, 1 PT, 2 TR; its number, ISP/TSP, TSP, TCW, PCW,
	// tile clip, vertex count) and 7 a vertex (x, y, 1/w, u, v, colour, its number in the frame: the order the game
	// sent it in), all ones between two strips
	f = fopen((path + ".bin").c_str(), "wb");
	if (f == nullptr)
		return;
	const std::vector<PolyParam> *lists[] = { &rc.global_param_op, &rc.global_param_pt, &rc.global_param_tr };
	for (u32 l = 0; l < std::size(lists); l++)
		for (size_t i = 0; i < lists[l]->size(); i++)
		{
			const PolyParam& pp = (*lists[l])[i];
			const u32 header[8] = { l, (u32)i, pp.isp.full, pp.tsp.full, pp.tcw.full, pp.pcw.full, pp.tileclip, pp.count };
			fwrite(header, sizeof(header), 1, f);
			for (u32 j = 0; j < pp.count; j++)
			{
				const u32 v = rc.idx[pp.first + j];
				u32 words[7] = { ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, v };
				if (v < rc.verts.size())
				{
					const Vertex& vt = rc.verts[v];
					const float floats[5] = { vt.x, vt.y, vt.z, vt.u, vt.v };
					memcpy(words, floats, sizeof(floats));
					memcpy(&words[5], vt.col, sizeof(u32));
				}
				fwrite(words, sizeof(words), 1, f);
			}
		}
	fclose(f);
}

static u32 fbAddrHistory[2] { 1, 1 };

class PvrMessageQueue
{
	using lock_guard = std::lock_guard<std::mutex>;

public:
	enum MessageType { NoMessage = -1, Render, RenderFramebuffer, Present, Stop };
	struct Message
	{
		Message() = default;
		Message(MessageType type, FramebufferInfo config)
			: type(type), config(config) {}

		MessageType type = NoMessage;
		FramebufferInfo config;
	};

	void enqueue(MessageType type, FramebufferInfo config = FramebufferInfo())
	{
		Message msg { type, config };
		if (config::ThreadedRendering)
		{
			// FIXME need some synchronization to avoid blinking in densha de go
			// or use !threaded rendering for emufb?
			// or read framebuffer vram on emu thread
			bool dupe;
			do {
				dupe = false;
				{
					const lock_guard lock(mutex);
					for (const auto& m : queue)
						if (m.type == type) {
							dupe = true;
							break;
						}
					if (!dupe || type == Present) {
						// Bound the queue to keep the emu-thread producer and
						// the renderer-thread consumer from drifting apart.
						// Render/RenderFramebuffer/Stop are already deduplicated
						// above, but Present is intentionally allowed to repeat
						// and can stack up indefinitely if the consumer stalls
						// (notably under libretro frontends, which drive the
						// swap from their own video callback). Unbounded growth
						// here is the producer side of progressive audio/video
						// drift in long sessions: the SH4 keeps running ahead
						// while pending Presents pile up. Drop the oldest
						// pending Present to keep latency bounded.
						constexpr size_t MAX_QUEUE_DEPTH = 4;
						if (queue.size() >= MAX_QUEUE_DEPTH)
						{
							for (auto it = queue.begin(); it != queue.end(); ++it)
							{
								if (it->type == Present)
								{
									queue.erase(it);
									break;
								}
							}
						}
						queue.push_back(msg);
						dupe = false;
					}
				}
				if (dupe)
				{
					if (type == Stop)
						return;
					auto waitStart = perfNow();
					dequeueEvent.Wait();
					perfWaited(waitStart);
				}
			} while (dupe);
			enqueueEvent.Set();
		}
		else
		{
			setDefaultRoundingMode();
			// drain the queue after switching to !threaded rendering
			while (!queue.empty())
				waitAndExecute();
			execute(msg);
			Sh4cntx.restoreHostRoundingMode();
		}
	}

	bool waitAndExecute(int timeoutMs = -1)
	{
		return execute(dequeue(timeoutMs));
	}

	void reset() {
		const lock_guard lock(mutex);
		queue.clear();
	}

	void cancelEnqueue()
	{
		const lock_guard lock(mutex);
		for (auto it = queue.begin(); it != queue.end(); )
		{
			if (it->type != Render)
				it = queue.erase(it);
			else
				++it;
		}
		dequeueEvent.Set();
	}
private:
	Message dequeue(int timeoutMs = -1)
	{
		FC_PROFILE_SCOPE;

		Message msg;
		while (true)
		{
			{
				const lock_guard lock(mutex);
				if (!queue.empty())
				{
					msg = queue.front();
					queue.pop_front();
				}
			}
			if (msg.type != NoMessage) {
				dequeueEvent.Set();
				break;
			}
			if (timeoutMs == -1)
				enqueueEvent.Wait();
			else if (!enqueueEvent.Wait(timeoutMs))
				break;
		}
		return msg;
	}

	bool execute(Message msg)
	{
		switch (msg.type)
		{
		case Render:
			render();
			return true;
		case RenderFramebuffer:
			renderFramebuffer(msg.config);
			return true;
		case Present:
			present();
			return true;
		case Stop:
		case NoMessage:
		default:
			return false;
		}
	}

	void render()
	{
		FC_PROFILE_SCOPE;

		TA_context *taContext = DequeueRender();
		if (taContext == nullptr)
			return;
		perfTrace(taContext->rend.isRTT ? 'd' : 'D');
		auto renderStart = perfNow();
		perfDrawCalls = 0;

		// tile clipping is used to calculate framebuffer size in RTT below
		setTileClipping(taContext->rend);
		int width, height;
		getScaledFramebufferSize(taContext->rend, width, height);
		taContext->rend.framebufferWidth = width;
		taContext->rend.framebufferHeight = height;
		bool renderToScreen = !taContext->rend.isRTT && !config::EmulateFramebuffer;
#ifdef LIBRETRO
		if (renderToScreen)
			retro_resize_renderer(taContext->rend.framebufferWidth, taContext->rend.framebufferHeight,
					getOutputFramebufferAspectRatio());
#endif
		const bool offThread = renderer->parsesOffThread();
		if (offThread)
		{
			const auto parseStart = perfNow();
			perfTrace('p');
			parseWait();
			perfTrace('P');
			perfRenderBlocked(2, parseStart);
		}
		{
			FC_PROFILE_SCOPE_NAMED("Renderer::Process");
			const auto processStart = perfNow();
			try {
				renderer->Process(taContext);
			} catch (...) {
				if (!taContext->endSignaled)
					renderEnd.Set();
				rend_allow_rollback();
				FinishRender(taContext);
				throw;
			}
			perfProcessed(processStart);
		}

		if (renderToScreen && !taContext->endSignaled)
			// If rendering to texture or in full framebuffer emulation, continue locking until the frame is rendered
			renderEnd.Set();
		rend_allow_rollback();
		// Deadcast: the next frame may be queued, and parsed, while this one is drawn
		if (offThread)
		{
			ReleaseRender(taContext);
			perfTrace('X');
		}
		{
			// Deadcast: the polygons of this frame, after a shot (spg.cpp, DEADCAST_DUMP_POLYS)
			const int dumpAt = polyDumpAt.load();
			if (dumpAt >= 0 && !taContext->rend.isRTT)
			{
				polyDumpAt = -1;
				dumpPolys(taContext->rend, std::string(getenv("DEADCAST_SHOTS") ? getenv("DEADCAST_SHOTS") : "/tmp") + "/polys-" + std::to_string(dumpAt) + "s.txt");
			}
			FC_PROFILE_SCOPE_NAMED("Renderer::Render");
			try {
				renderer->Render();
			} catch (...) {
				if (!renderToScreen && !taContext->endSignaled)
					renderEnd.Set();
				if (offThread)
					RecycleRender(taContext);
				else
					FinishRender(taContext);
				throw;
			}
		}

		perfTrace('R');
		perfRendered(renderStart, perfDrawCalls, (unsigned)taContext->rend.verts.size(), taContext->rend.isRTT);
		if (!renderToScreen && !taContext->endSignaled)
			renderEnd.Set();
		else if (config::DelayFrameSwapping && fb_w_cur == FB_R_SOF1)
			present();

		//clear up & free data ..
		if (offThread)
			RecycleRender(taContext);
		else
			FinishRender(taContext);
	}

	void renderFramebuffer(const FramebufferInfo& config)
	{
		FC_PROFILE_SCOPE;

#ifdef LIBRETRO
		int w, h;
		getDCFramebufferReadSize(config, w, h);
		retro_resize_renderer(w, h, getDCFramebufferAspectRatio());
#endif
		renderer->RenderFramebuffer(config);
	}

	void present()
	{
		FC_PROFILE_SCOPE;

		perfTrace('S');
		const bool shown = renderer->Present();
		perfTrace('T');
		if (shown)
		{
			presented = true;
			if (!config::ThreadedRendering && !config::VblankPacing && !ggpo::active())
				emu.getSh4Executor()->Stop();
#ifdef LIBRETRO
			retro_rend_present();
#endif
		}
	}

	std::mutex mutex;
	cResetEvent enqueueEvent;
	cResetEvent dequeueEvent;
	std::deque<Message> queue;
};

static PvrMessageQueue pvrQueue;

bool rend_single_frame(const bool& enabled)
{
	FC_PROFILE_SCOPE;

	const int timeout = SPG_CONTROL.isPAL() ? 23 : 20;
	presented = false;
	while (enabled && !presented)
		if (!pvrQueue.waitAndExecute(timeout))
			return false;
	return true;
}

class SwapIntervalDetector
{
public:
	SwapIntervalDetector() {
		EventManager::listen(Event::LoadState, eventHandler, this);
		reset();
	}
	~SwapIntervalDetector() {
		EventManager::unlisten(Event::LoadState, eventHandler, this);
	}

	void render()
	{
		u64 now = sh4_sched_now64();
		if (lastRender != 0)
			renderInterval = now - lastRender;
		lastRender = now;
		renders++;
	}

	void vblank()
	{
		avgRenderInterval = 0.1f * renderInterval + 0.9f * avgRenderInterval;

		// Force transition to 60 FPS if the game swap interval is 1 for 3 consecutive frames.
		// Displaying a 60 FPS game at 30 FPS makes the game run in slo-mo and breaks audio.
		if (renders != 0)
		{
			renders = 0;
			rendersFullSpeed++;
			if (rendersFullSpeed >= 3)
			{
				// force 60/50 FPS now
				lastInterval = 1;
				currentInterval = 1;
				return;
			}
		}
		else {
			rendersFullSpeed = 0;
		}

		const float vblankPerRender = avgRenderInterval / (SPG_CONTROL.isPAL() ? 20_sh4ms : 16667_sh4us);
		int interval = std::round(vblankPerRender);
		float frac = std::abs(vblankPerRender - interval);

		if ((interval == 2 && frac <= .05f)
				|| (interval == 1 && frac <= .2f))
		{
			if (lastInterval == (int)interval)
			{
				if (++stable >= 10)
					currentInterval = std::min(lastInterval, 2);
				unstable = 0;
			}
			else
			{
				stable = 0;
				lastInterval = interval;
				unstable++;
			}
		}
		else {
			stable = 0;
			unstable++;
		}
		if (unstable >= 30 && vblankPerRender < 2.f)
			// Force swap interval to 1 if the frame rate is off over 30 frames
			// Helps with games that render slightly above 30 FPS (ECCO 33 FPS, Armada ~40 FPS)
			currentInterval = 1;
	}

	int swapInterval() const {
		return currentInterval;
	}

	void reset()
	{
		lastInterval = 1;
		stable = 0;
		unstable = 0;
		currentInterval = 1;

		lastRender = 0;
		renderInterval = 0;
		avgRenderInterval = 0.f;
		renders = 0;
		rendersFullSpeed = 0;
	}

private:
	static void eventHandler(Event event, void *arg) {
		SwapIntervalDetector *self = (SwapIntervalDetector *)arg;
		self->lastRender = 0;
		self->lastInterval = 1;
	}

	int lastInterval;
	int stable;
	int unstable;
	int currentInterval;

	u64 lastRender;
	u64 renderInterval;
	float avgRenderInterval;
	int renders;
	int rendersFullSpeed;
};
static SwapIntervalDetector swapIntervalDetector;


Renderer* rend_norend();
Renderer* rend_Vulkan();

// Deadcast: Vulkan is the only renderer
static void rend_create_renderer()
{
#ifdef NO_REND
	renderer	 = rend_norend();
#else
	renderer = rend_Vulkan();
#endif
}

bool rend_init_renderer()
{
	rendererEnabled = true;
	if (renderer == nullptr)
		rend_create_renderer();
	bool success = renderer != nullptr && renderer->Init();
	if (!success) {
		delete renderer;
		renderer = rend_norend();
		renderer->Init();
	}
	return success;
}

void rend_term_renderer()
{
	// Drain and stop the queue first so that any in-flight Render/Present
	// messages cannot be dispatched against a renderer that is about to be
	// destroyed. This is called from many libretro entry points (context
	// reset/destroy, deinit, content load, renderer switch) where the emu
	// thread may still be holding queued work; without cancelling first
	// we can race the consumer thread into a null renderer dereference and
	// also leave the producer side wedged, which manifests as audio/video
	// drift after a renderer switch.
	rend_cancel_emu_wait();
	parseStop();

	if (renderer != nullptr)
	{
		renderer->Term();
		delete renderer;
		renderer = nullptr;
	}
}

void rend_reset()
{
	parseWait();
	FinishRender(DequeueRender());
	render_called = false;
	pend_rend = false;
	FrameCount = 1;
	fb_w_cur = 1;
	pvrQueue.reset();
	rendererEnabled = true;
	fbAddrHistory[0] = 1;
	fbAddrHistory[1] = 1;
	swapIntervalDetector.reset();
}

void rend_start_render()
{
	render_called = true;
	pend_rend = false;

	TA_context *ctx = nullptr;
	u32 addresses[MAX_PASSES];
	int count = getTAContextAddresses(addresses);
	if (count > 0)
	{
		ctx = tactx_Pop(addresses[0]);
		if (ctx != nullptr)
		{
			TA_context *linkedCtx = ctx;
			for (int i = 1; i < count; i++)
			{
				linkedCtx->nextContext = tactx_Pop(addresses[i]);
				if (linkedCtx->nextContext != nullptr)
					linkedCtx = linkedCtx->nextContext;
				else
					INFO_LOG(PVR, "rend_start_render: Context%d @ %x not found", i, addresses[i]);
			}
		}
		else
			INFO_LOG(PVR, "rend_start_render: Context0 @ %x not found", addresses[0]);
	}
	else
		INFO_LOG(PVR, "rend_start_render: No context not found");

	scheduleRenderDone(ctx);

	if (ctx == nullptr)
		return;

	FillBGP(ctx);

	ctx->rend.isRTT = (FB_W_SOF1 & 0x1000000) != 0;
	ctx->rend.fb_W_SOF1 = FB_W_SOF1;
	ctx->rend.fb_W_CTRL.full = FB_W_CTRL.full;

	ctx->rend.globClip.x = (TA_GLOB_TILE_CLIP.tile_x_num + 1) * 32;
	ctx->rend.globClip.y = (TA_GLOB_TILE_CLIP.tile_y_num + 1) * 32;
	ctx->rend.scaler_ctl = SCALER_CTL;
	ctx->rend.fbClip.origin.x = FB_X_CLIP.min;
	ctx->rend.fbClip.origin.y = FB_Y_CLIP.min;
	ctx->rend.fbClip.size.x = FB_X_CLIP.max - FB_X_CLIP.min + 1;
	ctx->rend.fbClip.size.y = FB_Y_CLIP.max - FB_Y_CLIP.min + 1;
	ctx->rend.fb_W_LINESTRIDE = FB_W_LINESTRIDE.stride;

	ctx->rend.fog_clamp_min = FOG_CLAMP_MIN;
	ctx->rend.fog_clamp_max = FOG_CLAMP_MAX;

	if (!ctx->rend.isRTT)
	{
		if (FB_W_SOF1 != fbAddrHistory[0] && FB_W_SOF1 != fbAddrHistory[1])
		{
			ctx->rend.clearFramebuffer = true;
			fbAddrHistory[0] = fbAddrHistory[1];
			fbAddrHistory[1] = FB_W_SOF1;
		}
		else {
			ctx->rend.clearFramebuffer = false;
		}
		ggpo::endOfFrame();
		swapIntervalDetector.render();
		if (!config::EmulateFramebuffer)
			ctx->rend.swapInterval = swapIntervalDetector.swapInterval();
		else
			ctx->rend.swapInterval = 1;
	}

	if (QueueRender(ctx))
	{
		palette_update();
		pend_rend = true;
		parseQueued(ctx);
		perfTrace(ctx->rend.isRTT ? 'r' : 'e');
		pvrQueue.enqueue(PvrMessageQueue::Render);
		if (!config::DelayFrameSwapping && !ctx->rend.isRTT && !config::EmulateFramebuffer)
			pvrQueue.enqueue(PvrMessageQueue::Present);
	}
}

int rend_end_render(int tag, int cycles, int jitter, void *arg)
{
	if (settings.platform.isNaomi2())
	{
		asic_RaiseInterruptBothCLX(holly_RENDER_DONE);
		asic_RaiseInterruptBothCLX(holly_RENDER_DONE_isp);
		asic_RaiseInterruptBothCLX(holly_RENDER_DONE_vd);
	}
	else
	{
		asic_RaiseInterrupt(holly_RENDER_DONE);
		asic_RaiseInterrupt(holly_RENDER_DONE_isp);
		asic_RaiseInterrupt(holly_RENDER_DONE_vd);
	}
	if (pend_rend && config::ThreadedRendering)
	{
		auto waitStart = perfNow();
		renderEnd.Wait();
		perfWaited(waitStart);
	}

	return 0;
}

void rend_vblank()
{
	if (config::EmulateFramebuffer
			|| (!render_called && fb_dirty && FB_R_CTRL.fb_enable))
	{
		if (rend_is_enabled())
		{
			FramebufferInfo fbInfo;
			fbInfo.update();
			pvrQueue.enqueue(PvrMessageQueue::RenderFramebuffer, fbInfo);
			pvrQueue.enqueue(PvrMessageQueue::Present);
			if (!config::EmulateFramebuffer)
				DEBUG_LOG(PVR, "Direct framebuffer write detected");
		}
		fb_dirty = false;
	}
	render_called = false;
	check_framebuffer_write();
	emu.vblank();
	swapIntervalDetector.vblank();
}

void check_framebuffer_write()
{
	u32 fb_size = (FB_R_SIZE.fb_y_size + 1) * (FB_R_SIZE.fb_x_size + FB_R_SIZE.fb_modulus) * 4;
	fb_watch_addr_start = (SPG_CONTROL.interlace ? FB_R_SOF2 : FB_R_SOF1) & VRAM_MASK;
	fb_watch_addr_end = fb_watch_addr_start + fb_size;
}

void rend_cancel_emu_wait()
{
	if (config::ThreadedRendering)
	{
		FinishRender(NULL);
		renderEnd.Set();
		rend_allow_rollback();
		pvrQueue.cancelEnqueue();
		// Needed for android where this function may be called
		// from a thread different from the UI one
		pvrQueue.enqueue(PvrMessageQueue::Stop);
	}
}

void rend_set_fb_write_addr(u32 fb_w_sof1)
{
	if (fb_w_sof1 & 0x1000000)
		// render to texture
		return;
	fb_w_cur = fb_w_sof1;
}

void rend_swap_frame(u32 fb_r_sof)
{
	if (!config::EmulateFramebuffer && fb_r_sof == fb_w_cur && rend_is_enabled())
	{
		perfTrace('f');
		pvrQueue.enqueue(PvrMessageQueue::Present);
	}
}

void rend_disable_rollback()
{
	vramRollback.Reset();
}

void rend_allow_rollback()
{
	vramRollback.Set();
}

void rend_start_rollback()
{
	if (config::ThreadedRendering)
		vramRollback.Wait();
}

void rend_enable_renderer(bool enabled) {
	rendererEnabled = enabled;
}

bool rend_is_enabled() {
	return rendererEnabled;
}

void rend_serialize(Serializer& ser)
{
	ser << fb_w_cur;
	ser << render_called;
	ser << fb_dirty;
	ser << fb_watch_addr_start;
	ser << fb_watch_addr_end;
}
void rend_deserialize(Deserializer& deser)
{
	deser >> fb_w_cur;
	if (deser.version() >= Deserializer::V20)
	{
		deser >> render_called;
		deser >> fb_dirty;
		deser >> fb_watch_addr_start;
		deser >> fb_watch_addr_end;
	}
	pend_rend = false;
	fbAddrHistory[0] = 1;
	fbAddrHistory[1] = 1;
}
