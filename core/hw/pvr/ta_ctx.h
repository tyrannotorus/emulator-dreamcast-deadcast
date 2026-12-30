// From Flycast, changed for Deadcast by tyrannotorus since 2026-10-30: https://github.com/tyrannotorus/emulator-dreamcast-deadcast
// Changes: Copyright 2026 tyrannotorus
#pragma once
#include "types.h"
#include "ta_structs.h"
#include "pvr_regs.h"
#include "oslib/oslib.h"
#include <glm/glm.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <new>
#include <type_traits>
#include <vector>

class BaseTextureCacheData;
struct N2LightModel;

//Vertex storage types
// Deadcast: only what the GPU reads of a vertex (28 bytes), to cut the memory traffic that slows the
// SH4 thread. The second volume of two-volume polygons is not kept: the renderer never drew it.
struct Vertex
{
	float x,y,z;

	u8 col[4];
	u8 spc[4];

	float u,v;
};
// Deadcast: a Naomi 2 vertex as elan.cpp makes it; its normal goes to rend_context::normals
// (ta_add_vertex), the rest is not kept
struct N2Vertex : Vertex
{
	// Two volumes format
	u8 col1[4];
	u8 spc1[4];

	float u1,v1;

	// Naomi2 normal
	float nx,ny,nz;
};
struct VertexNormal
{
	float nx,ny,nz;
};

struct PolyParam
{
	u32 first;		//entry index , holds vertex/pos data
	u32 count;

	BaseTextureCacheData *texture;

	TSP tsp;
	TCW tcw;
	PCW pcw;
	ISP_TSP isp;
	float zvZ;
	u32 tileclip;
	TSP tsp1;
	TCW tcw1;
	BaseTextureCacheData *texture1;

	int mvMatrix;
	int normalMatrix;
	int projMatrix;
	float glossCoef[2];
	int lightModel;
	bool envMapping[2];
	bool constantColor[2];
	// Deadcast (markSolid, ta_util.cpp): a later strip reaches behind its solid pixels; all its pixels are solid
	bool solidDepth;
	bool allSolid;
	// Deadcast: a vertex may be infinite, and then is left out of the index (ta_strips.h)
	bool suspect;
	// Deadcast: the vertices its index names, all of them from lowest to highest, once it is made with primitive restart
	// (else none are noted). For Drawer::hintIndexRange
	u32 lowest;
	u32 highest;

	void noVertices()
	{
		lowest = ~0u;
		highest = 0;
	}
	// Indices put down for one strip: in order (ta_strips.h)
	void addVertices(const u32 *strip, const u32 *end)
	{
		if (strip == end)
			return;
		lowest = std::min(lowest, strip[0]);
		highest = std::max(highest, end[-1]);
	}

	void init()
	{
		first = 0;
		count = 0;
		texture = nullptr;
		tsp.full = 0;
		tcw.full = 0;
		pcw.full = 0;
		isp.full = 0;
		zvZ = 0;
		tileclip = 0;
		tsp1.full = -1;
		tcw1.full = -1;
		texture1 = nullptr;

		mvMatrix = -1;
		normalMatrix = -1;
		projMatrix = -1;
		glossCoef[0] = 0;
		glossCoef[1] = 0;
		lightModel = -1;
		envMapping[0] = false;
		envMapping[1] = false;
		constantColor[0] = false;
		constantColor[1] = false;
		solidDepth = false;
		allSolid = false;
		suspect = true;
		noVertices();
	}

	// Deadcast: its solid pixels' depth is written as it is drawn, or in a pass before the list
	bool writesSolidDepth() const { return solidDepth && allSolid; }
	bool needsSolidDepthPass() const { return solidDepth && !allSolid; }

	// two words at a time
	template<typename T>
	static u64 pair(const T& first)
	{
		u64 words;
		memcpy(&words, &first, sizeof(words));
		return words;
	}
	// what counts of pcw and isp
	static constexpr u64 DrawnBy = 0xF4000000000300CEull;

	// Deadcast: the same for polygons equivalent as below
	u64 equivalenceHash() const
	{
		u64 h = pair(tsp) * 0x9E3779B97F4A7C15ull;
		h = (h ^ (h >> 32) ^ (pair(pcw) & DrawnBy)) * 0xC2B2AE3D27D4EB4Full;
		h = (h ^ (h >> 32) ^ pair(tsp1) ^ tileclip) * 0x9E3779B97F4A7C15ull;
		return h;
	}

	bool equivalentIgnoreCullingDirection(const PolyParam& other) const
	{
		// what differs most often first
		static_assert(offsetof(PolyParam, tcw) == offsetof(PolyParam, tsp) + 4);
		static_assert(offsetof(PolyParam, isp) == offsetof(PolyParam, pcw) + 4);
		static_assert(offsetof(PolyParam, tcw1) == offsetof(PolyParam, tsp1) + 4);
		if (pair(tsp) != pair(other.tsp)
				|| ((pair(pcw) ^ pair(other.pcw)) & DrawnBy) != 0
				|| tileclip != other.tileclip
				|| pair(tsp1) != pair(other.tsp1)
				|| mvMatrix != other.mvMatrix)
			return false;
		// the rest is set for Naomi 2 only (ta_add_poly)
		if (mvMatrix == -1)
			return true;
		return normalMatrix == other.normalMatrix
			&& projMatrix == other.projMatrix
			&& glossCoef[0] == other.glossCoef[0]
			&& glossCoef[1] == other.glossCoef[1]
			&& lightModel == other.lightModel
			&& envMapping[0] == other.envMapping[0]
			&& constantColor[0] == other.constantColor[0]
			&& envMapping[1] == other.envMapping[1]
			&& constantColor[1] == other.constantColor[1];
	}

	bool isNaomi2() const { return projMatrix != -1; }
};

struct ModifierVolumeParam
{
	u32 first;
	u32 count;
	ISP_Modvol isp;
	u32 tileclip;

	int mvMatrix;
	int projMatrix;

	void init()
	{
		first = 0;
		count = 0;
		isp.full = 0;
		tileclip = 0;
		mvMatrix = -1;
		projMatrix = -1;
	}

	bool isNaomi2() const { return projMatrix != -1; }
};

struct ModTriangle
{
	f32 x0,y0,z0,x1,y1,z1,x2,y2,z2;
};

// Deadcast: a strip of a translucent list, until the order they are drawn in is known. Only what is drawn together then gets
// a PolyParam (buildTranslucent)
struct TranslucentStrip
{
	float x0, y0, z0;	// what its vertices span, but for the infinite ones
	u32 first;
	float x1, y1, z1;
	u32 count;
	u32 poly;			// its polygon, in the list's own
	u32 depth;			// the lowest z of all its vertices, as unsigned bits
	u8 alpha0, alpha1;	// the lowest and the highest of the base colour
	bool suspect;		// PolyParam::suspect
	bool unbounded;		// it has an infinite vertex
	bool solidDepth;	// PolyParam::solidDepth, allSolid
	bool allSolid;
	u16 unused;
};
static_assert(sizeof(TranslucentStrip) == 48);

constexpr size_t MAX_PASSES = 10;

// Deadcast: vertices and indices, by the ten thousand a frame. Its user writes past the end, in room made before, and
// then moves the end.
template<typename T>
class Storage
{
	static_assert(std::is_trivially_copyable_v<T>);
	T *first = nullptr;
	T *last = nullptr;
	T *limit = nullptr;

public:
	Storage() = default;
	Storage(const Storage&) = delete;
	Storage& operator=(const Storage&) = delete;
	~Storage() {
		free(first);
	}

	T *data() { return first; }
	const T *data() const { return first; }
	T *end() { return last; }
	const T *end() const { return last; }
	size_t size() const { return last - first; }
	bool empty() const { return last == first; }
	T& operator[](size_t i) { return first[i]; }
	const T& operator[](size_t i) const { return first[i]; }
	T& back() { return last[-1]; }

	void clear() { last = first; }
	// up to what was written
	void setEnd(T *end) { last = end; }

	// room for so many more: returns the end, where they go
	T *room(size_t count)
	{
		if ((size_t)(limit - last) < count)
		{
			const size_t used = size();
			const size_t total = std::max(used + count, (size_t)(limit - first) * 2);
			T *p = (T *)realloc((void *)first, total * sizeof(T));
			if (p == nullptr)
				throw std::bad_alloc();
			first = p;
			last = p + used;
			limit = p + total;
		}
		return last;
	}
	void push_back(const T& value)
	{
		const T copy = value;
		*room(1) = copy;
		last++;
	}
};

struct  tad_context
{
	u8* thd_data;
	u8* thd_root;
	u8* thd_old_data;

	void Clear()
	{
		thd_old_data = thd_data = thd_root;
	}

	void ClearPartial()
	{
		thd_old_data = thd_data;
		thd_data = thd_root;
	}

	u8* End()
	{
		return thd_data == thd_root ? thd_old_data : thd_data;
	}

	void Reset(u8* ptr)
	{
		thd_root = ptr;
		Clear();
	}
};

struct RenderPass {
	bool autosort;
	bool z_clear;
	bool mv_op_tr_shared;	// Use opaque modvols geometry for translucent modvols
	u32 op_count;
	u32 mvo_count;
	u32 pt_count;
	u32 tr_count;
	u32 mvo_tr_count;
	u32 sorted_tr_count;
};

struct N2Matrix
{
	float mat[16];
};

struct N2Light
{
	float color[4];
	float direction[4];	// For parallel/spot
	float position[4];		// For spot/point

	int parallel;
	int routing;
	int dmode;
	int smode;

	int diffuse[2];
	int specular[2];

	float attnDistA;
	float attnDistB;
	float attnAngleA;	// For spot
	float attnAngleB;
	int distAttnMode;	// For spot/point
	int _pad[3];
};

struct N2LightModel
{
	N2Light lights[16];

	float ambientBase[2][4];	// base ambient colors
	float ambientOffset[2][4];	// offset ambient colors
	int ambientMaterialBase[2];	// base ambient light is multiplied by model material/color
	int ambientMaterialOffset[2];// offset ambient light is multiplied by model material/color

	int lightCount;
	int useBaseOver;			// base color overflows into offset color
	int bumpId1;				// Light index for vol0 bump mapping
	int bumpId2;				// Light index for vol1 bump mapping
};

struct SortedTriangle
{
	u32 polyIndex;
	u32 first;
	u32 count;
};

struct Rect
{
	Rect() = default;
	Rect(const glm::ivec2& origin, const glm::ivec2& size)
		: origin(origin), size(size)
	{}

	glm::ivec2 origin;
	glm::ivec2 size;

	glm::ivec2 bottomRight() const {
		return origin + size - glm::ivec2(1, 1);
	}
};

struct rend_context
{
	f32 fZ_max;

	bool isRTT;
	bool clearFramebuffer;
	
	glm::ivec2 globClip;
	SCALER_CTL_type scaler_ctl;
	Rect fbClip;
	Rect tileClip;
	u32 fb_W_LINESTRIDE;
	u32 fb_W_SOF1;
	FB_W_CTRL_type fb_W_CTRL;
	u32 framebufferWidth;
	u32 framebufferHeight;
	int swapInterval;
	
	RGBAColor fog_clamp_min;
	RGBAColor fog_clamp_max;

	Storage<Vertex> verts;
	std::vector<VertexNormal> normals;	// Deadcast: Naomi 2's, for the vertices at the same index (ta_add_vertex)
	Storage<u32> idx;
	Storage<ModTriangle> modtrig;
	std::vector<ModifierVolumeParam> global_param_mvo;
	std::vector<ModifierVolumeParam> global_param_mvo_tr;

	std::vector<PolyParam> global_param_op;
	std::vector<PolyParam> global_param_pt;
	std::vector<PolyParam> global_param_tr;
	std::vector<RenderPass> render_passes;
	std::vector<SortedTriangle> sortedTriangles;

	std::vector<N2Matrix> matrices;
	std::vector<N2LightModel> lightModels;

	void Clear()
	{
		idx.clear();
		global_param_op.clear();
		global_param_pt.clear();
		global_param_tr.clear();
		modtrig.clear();
		global_param_mvo.clear();
		global_param_mvo_tr.clear();
		render_passes.clear();
		sortedTriangles.clear();

		// Reserve space for background poly
		global_param_op.emplace_back();
		global_param_op.back().init();
		verts.clear();
		verts.setEnd(verts.room(4) + 4);
		normals.clear();

		fZ_max = 1.0f;
		matrices.clear();
		lightModels.clear();
		clearFramebuffer = false;
	}

	void newRenderPass();
};

#define TA_DATA_SIZE 8_MB

//vertex lists
struct TA_context
{
	u32 Address;
	u32 lastFrameUsed;

	tad_context tad;
	rend_context rend;

	TA_context *nextContext = nullptr;
	bool parsed = false;	// Deadcast: parsed off the renderer's thread, its textures still to fetch
	bool endSignaled = false;	// Deadcast: the emulation let go on as it was queued (Renderer_if.cpp)
	/*
		Dreamcast games use up to 20k vtx, 30k idx, 1k (in total) parameters.
		at 30 fps, thats 600kvtx (900 stripped)
		at 20 fps thats 1.2M vtx (~ 1.8M stripped)

		allocations allow much more than that !

		some stats:
			recv:   idx: 33528, vtx: 23451, op: 128, pt: 4, tr: 133, mvo: 14, modt: 342
			sc:     idx: 26150, vtx: 17417, op: 162, pt: 12, tr: 244, mvo: 6, modt: 2044
			doa2le: idx: 47178, vtx: 34046, op: 868, pt: 0, tr: 354, mvo: 92, modt: 976 (overruns)
			ika:    idx: 46748, vtx: 33818, op: 984, pt: 9, tr: 234, mvo: 10, modt: 16, ov: 0  
			ct:     idx: 30920, vtx: 21468, op: 752, pt: 0, tr: 360, mvo: 101, modt: 732, ov: 0
			sa2:    idx: 36094, vtx: 24520, op: 1330, pt: 10, tr: 177, mvo: 39, modt: 360, ov: 0
	*/

	u8 *getTADataBegin() {
		return tad.thd_root;
	}

	u8 *getTADataEnd() {
		return tad.End();
	}

	void Alloc()
	{
		tad.Reset((u8*)allocAligned(32, TA_DATA_SIZE));

		rend.verts.room(32768);
		memset((void *)rend.verts.data(), 0, 4 * sizeof(Vertex));
		rend.idx.room(32768);
		rend.global_param_op.reserve(4096);
		rend.global_param_pt.reserve(4096);
		rend.global_param_tr.reserve(4096);
		rend.global_param_mvo.reserve(4096);
		rend.global_param_mvo_tr.reserve(4096);
		rend.modtrig.room(16384);

		if (settings.platform.isNaomi2())
		{
			rend.matrices.reserve(2000);
			rend.lightModels.reserve(150);
		}
		Reset();
	}

	void Reset()
	{
		verify(tad.End() - tad.thd_root <= (ptrdiff_t)TA_DATA_SIZE);
		tad.Clear();
		nextContext = nullptr;
		rend.Clear();
		parsed = false;
		endSignaled = false;
	}

	~TA_context()
	{
		verify(tad.End() - tad.thd_root <= (ptrdiff_t)TA_DATA_SIZE);
		freeAligned(tad.thd_root);
	}
};

extern TA_context* ta_ctx;
// Deadcast: what 32 bytes sent to the TA read and write, together, for the dynarec's store queue flush (rec_arm64.cpp)
struct alignas(64) TaFeed
{
	u8 *limit;			// where the data may no longer be written: nullptr without a context, or when it was full
	tad_context tad;
	u8 fsm[2049];		// the TA's state machine (ta.cpp); [2048] stores the current state

	void setLimit(bool context) {
		limit = context && tad.thd_old_data - tad.thd_root < (ptrdiff_t)TA_DATA_SIZE ? tad.thd_root + TA_DATA_SIZE : nullptr;
	}
};
extern TaFeed taFeed;
static constexpr tad_context& ta_tad = taFeed.tad;
static constexpr u8 (&ta_fsm)[2049] = taFeed.fsm;

TA_context* tactx_Pop(u32 addr);
void tactx_Term();
TA_context *tactx_Alloc();

/*
	Ta Context

	Rend Context
*/

#define TACTX_NONE (0xFFFFFFFF)

void SetCurrentTARC(u32 addr);
bool QueueRender(TA_context* ctx);
// Deadcast: whether fast forward leaves this frame undrawn (ta_ctx.cpp)
bool fastForwardSkips();
TA_context* DequeueRender();
void FinishRender(TA_context* ctx);
void ReleaseRender(TA_context* ctx);
void RecycleRender(TA_context* ctx);

//must be moved to proper header
void FillBGP(TA_context* ctx);
void SerializeTAContext(Serializer& ser);
void DeserializeTAContext(Deserializer& deser);

void ta_add_poly(const PolyParam& pp);
void ta_add_poly(int listType, const ModifierVolumeParam& mvp);
void ta_add_vertex(const N2Vertex& vtx);
void ta_add_triangle(const ModTriangle& tri);
int ta_add_matrix(const float *matrix);
int ta_add_light(const N2LightModel& light);
u32 ta_add_ta_data(u32 *data, u32 size);
int getTAContextAddresses(u32 *addresses);
u32 ta_get_tileclip();
void ta_set_tileclip(u32 tileclip);
u32 ta_get_list_type();
void ta_set_list_type(u32 listType);
void ta_parse_reset();
void getRegionTileAddrAndSize(u32& address, u32& size);
void setTileClipping(rend_context& ctx);

void sortTriangles(rend_context& ctx, RenderPass& pass, const RenderPass& previousPass);
void fix_texture_bleeding(const std::vector<PolyParam>& polys, int first, int end, rend_context& ctx);
void fix_texture_bleeding(const PolyParam& poly, u32 first, u32 count, rend_context& ctx);
void makeIndex(std::vector<PolyParam>& polys, int first, int end, bool merge, rend_context& ctx);
int makePrimRestartIndex(std::vector<PolyParam>& polys, int first, int end, bool merge, rend_context& ctx);
// Deadcast: the corners at the 1/16 pixels the GPU would round them to, with their depth there (ta_corners.cpp).
// viewport: from the vertices to the pixels of a picture of this size
void placeCorners(rend_context& ctx, const glm::mat4& viewport, int width, int height);
void buildTranslucent(rend_context& ctx, RenderPass& pass, const RenderPass& previousPass, const std::vector<PolyParam>& polys,
		Storage<TranslucentStrip>& strips, bool primRestart);

class TAParserException : public FlycastException
{
public:
	TAParserException() : FlycastException("") {}
};
