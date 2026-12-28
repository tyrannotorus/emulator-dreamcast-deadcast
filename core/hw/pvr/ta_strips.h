// Part of Deadcast, written by tyrannotorus: https://github.com/tyrannotorus/emulator-dreamcast-deadcast
//
// The TA's strips made into the renderer's: their vertices (ta_vtx.cpp), two at a time, and their index (ta_util.cpp).
#pragma once
#include "ta_ctx.h"
#include "ta_structs.h"
#include <arm_neon.h>
#include <cstring>

namespace strips
{

//
// Vertices
//

// The face colours an intensity multiplies: the base colour, then the offset colour, for two vertices.
// Alpha takes no intensity, so it stands apart.
struct Faces
{
	uint8x16_t rgb;
	uint8x16_t alpha;

	Faces(u32 base, u32 offset)
	{
		const uint8x16_t both = vreinterpretq_u8_u64(vdupq_n_u64(base | ((u64)offset << 32)));
		const uint8x16_t alphas = vreinterpretq_u8_u32(vdupq_n_u32(0xff000000));
		rgb = vbicq_u8(both, alphas);
		alpha = vandq_u8(both, alphas);
	}
};

// What a strip's vertices add up to
struct Range
{
	// the nearest depth below 2^20, as its bits less those of 2^20: the depths at or above that come out the lowest
	static constexpr u32 DepthEnd = 0x49800000;
	u32 depth;
	// not finite once a coordinate is over 1e24 or not a number (Infinite takes over from there)
	float32x4_t size = vdupq_n_f32(0.f);

	explicit Range(float nearest)
	{
		memcpy(&depth, &nearest, sizeof(depth));
		depth -= DepthEnd;
	}
	float nearest() const
	{
		const u32 bits = depth + DepthEnd;
		float f;
		memcpy(&f, &bits, sizeof(f));
		return f;
	}
	void add(const u32 *vertex, uint8x16_t position)
	{
		const u32 z = vertex[3] - DepthEnd;
		depth = z > depth ? z : depth;
		size = vfmaq_n_f32(size, vreinterpretq_f32_u8(position), 1e14f);
	}
	// may a vertex have to be left out (isInfinite)
	bool isSuspect() const
	{
		const uint32x4_t exponents = vshlq_n_u32(vreinterpretq_u32_f32(size), 1);
		const uint16x4_t over = vmovn_u32(vcgeq_u32(exponents, vdupq_n_u32(0xff000000)));
		// (the first is the parameter word)
		return (vget_lane_u64(vreinterpret_u64_u16(over), 0) >> 16) != 0;
	}
};

// Colours and intensities from 0 to 1, given as their bits, to 0 to 255 in each lane's low byte. The top 16 bits
// count, and what is not a number is 255.
static inline uint32x4_t toBytes(uint32x4_t bits)
{
	bits = vandq_u32(bits, vdupq_n_u32(0xffff0000));
	const uint32x4_t negativeNaN = vcgtq_u32(bits, vdupq_n_u32(0xff800000));
	// (as integers, a positive NaN is over 1; below 0 becomes 0 in the conversion)
	const int32x4_t atMostOne = vminq_s32(vreinterpretq_s32_u32(bits), vdupq_n_s32(0x3f800000));
	return vorrq_u32(vcvtq_u32_f32(vmulq_n_f32(vreinterpretq_f32_s32(atMostOne), 255.f)), negativeNaN);
}

// A packed colour (ARGB) as the renderer has it: red, green, blue, alpha
static inline u32 unpackColour(u32 argb) {
	return (argb & 0xff00ff00) | ((argb >> 16) & 0xff) | ((argb & 0xff) << 16);
}

// The same from four floats: alpha, red, green, blue
static inline u32 packColour(const f32 *argb)
{
	static constexpr u8 Order[8] = { 4, 8, 12, 0, 255, 255, 255, 255 };
	const uint8x16_t bytes = vreinterpretq_u8_u32(toBytes(vld1q_u32((const u32 *)argb)));
	return vget_lane_u32(vreinterpret_u32_u8(vqtbl1_u8(bytes, vld1_u8(Order))), 0);
}

enum class Colour { Packed, Float, Intensity };

// Where a type of vertex has what (TA_Vertex0 to 14), in bytes. An offset of 0: it has none.
struct Format
{
	Colour colour;
	u8 base;
	u8 offset;
	bool uv;
	bool uv16;
	u8 size;
};
constexpr Format Formats[15] = {
	{ Colour::Packed, 24, 0, false, false, 32 },
	{ Colour::Float, 16, 0, false, false, 32 },
	{ Colour::Intensity, 24, 0, false, false, 32 },
	{ Colour::Packed, 24, 28, true, false, 32 },
	{ Colour::Packed, 24, 28, true, true, 32 },
	{ Colour::Float, 32, 48, true, false, 64 },
	{ Colour::Float, 32, 48, true, true, 64 },
	{ Colour::Intensity, 24, 28, true, false, 32 },
	{ Colour::Intensity, 24, 28, true, true, 32 },
	// two volumes: the second is not kept (Vertex)
	{ Colour::Packed, 16, 0, false, false, 32 },
	{ Colour::Intensity, 16, 0, false, false, 32 },
	{ Colour::Packed, 24, 28, true, false, 64 },
	{ Colour::Packed, 24, 28, true, true, 64 },
	{ Colour::Intensity, 24, 28, true, false, 64 },
	{ Colour::Intensity, 24, 28, true, true, 64 },
};

struct Shuffle { alignas(16) u8 index[16]; };

// x, y, z and the base colour, from a packed colour's vertex
template<u32 Type>
constexpr Shuffle packedFirst()
{
	constexpr u8 b = Formats[Type].base;
	return { { 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, (u8)(b + 2), (u8)(b + 1), b, (u8)(b + 3) } };
}
// the offset colour, u and v, then nothing (index 255), from the vertex, its offset colour's bytes at the given places
template<u32 Type>
constexpr Shuffle second(u8 uvAt, u8 c0, u8 c1, u8 c2, u8 c3)
{
	Shuffle s { { c0, c1, c2, c3, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 } };
	if constexpr (Formats[Type].uv16)
	{
		// v is before u, each the top half of its float
		s.index[6] = uvAt + 2;
		s.index[7] = uvAt + 3;
		s.index[10] = uvAt;
		s.index[11] = uvAt + 1;
	}
	else if constexpr (Formats[Type].uv)
		for (int i = 0; i < 8; i++)
			s.index[4 + i] = uvAt + i;
	return s;
}

// Two vertices of a type. Writes 4 bytes past the second. firstA, firstB: x, y, z and the base colour of each
template<u32 Type>
static inline __attribute__((always_inline)) void convert(const u8 *a, const u8 *b, uint8x16_t a0, uint8x16_t b0, Vertex *out,
		const Faces& faces, uint8x16_t& firstA, uint8x16_t& firstB)
{
	constexpr Format F = Formats[Type];
	u8 *o = (u8 *)out;
	const uint8x16_t a1 = vld1q_u8(a + 16);
	const uint8x16_t b1 = vld1q_u8(b + 16);

	if constexpr (F.colour == Colour::Packed)
	{
		static constexpr Shuffle First = packedFirst<Type>();
		static constexpr Shuffle Second = F.offset != 0
				? second<Type>(16, F.offset + 2, F.offset + 1, F.offset, F.offset + 3)
				: second<Type>(16, 255, 255, 255, 255);
		const uint8x16_t first = vld1q_u8(First.index);
		firstA = vqtbl2q_u8({ a0, a1 }, first);
		firstB = vqtbl2q_u8({ b0, b1 }, first);
		vst1q_u8(o, firstA);
		if constexpr (F.uv)
			vst1q_u8(o + 16, vqtbl2q_u8({ a0, a1 }, vld1q_u8(Second.index)));
		else
			vst1q_u8(o + 16, vdupq_n_u8(0));
		vst1q_u8(o + 28, firstB);
		if constexpr (F.uv)
			vst1q_u8(o + 44, vqtbl2q_u8({ b0, b1 }, vld1q_u8(Second.index)));
		else
			vst1q_u8(o + 44, vdupq_n_u8(0));
	}
	else
	{
		// a's base colour, a's offset colour, b's base colour, b's offset colour
		uint8x16_t colours;
		if constexpr (F.colour == Colour::Intensity)
		{
			static constexpr Shuffle Spread { { 0, 0, 0, 0, 4, 4, 4, 4, 8, 8, 8, 8, 12, 12, 12, 12 } };
			const uint64x2_t a1l = vreinterpretq_u64_u8(a1), b1l = vreinterpretq_u64_u8(b1);
			const uint64x2_t bits = F.base == 24 ? vzip2q_u64(a1l, b1l) : vzip1q_u64(a1l, b1l);
			const uint8x16_t light = vqtbl1q_u8(vreinterpretq_u8_u32(toBytes(vreinterpretq_u32_u64(bits))), vld1q_u8(Spread.index));
			const uint8x16_t low = vreinterpretq_u8_u16(vmull_u8(vget_low_u8(light), vget_low_u8(faces.rgb)));
			const uint8x16_t high = vreinterpretq_u8_u16(vmull_high_u8(light, faces.rgb));
			colours = vorrq_u8(vuzp2q_u8(low, high), faces.alpha);
		}
		else if constexpr (F.offset != 0)
		{
			static constexpr Shuffle Order { { 1, 2, 3, 0, 5, 6, 7, 4, 9, 10, 11, 8, 13, 14, 15, 12 } };
			const uint16x8_t abytes = vuzp1q_u16(vreinterpretq_u16_u32(toBytes(vld1q_u32((const u32 *)(a + F.base)))),
					vreinterpretq_u16_u32(toBytes(vld1q_u32((const u32 *)(a + F.offset)))));
			const uint16x8_t bbytes = vuzp1q_u16(vreinterpretq_u16_u32(toBytes(vld1q_u32((const u32 *)(b + F.base)))),
					vreinterpretq_u16_u32(toBytes(vld1q_u32((const u32 *)(b + F.offset)))));
			colours = vqtbl1q_u8(vuzp1q_u8(vreinterpretq_u8_u16(abytes), vreinterpretq_u8_u16(bbytes)), vld1q_u8(Order.index));
		}
		else
		{
			static constexpr Shuffle Order { { 4, 8, 12, 0, 255, 255, 255, 255, 20, 24, 28, 16, 255, 255, 255, 255 } };
			colours = vqtbl2q_u8({ vreinterpretq_u8_u32(toBytes(vreinterpretq_u32_u8(a1))),
					vreinterpretq_u8_u32(toBytes(vreinterpretq_u32_u8(b1))) }, vld1q_u8(Order.index));
		}
		const uint8x16_t swapped = vextq_u8(colours, colours, 8);
		firstA = vextq_u8(a0, colours, 4);
		firstB = vextq_u8(b0, swapped, 4);
		vst1q_u8(o, firstA);
		if constexpr (F.uv16)
		{
			static constexpr Shuffle SecondA = second<Type>(0, 20, 21, 22, 23);
			static constexpr Shuffle SecondB = second<Type>(0, 28, 29, 30, 31);
			vst1q_u8(o + 16, vqtbl2q_u8({ a1, colours }, vld1q_u8(SecondA.index)));
			vst1q_u8(o + 28, firstB);
			vst1q_u8(o + 44, vqtbl2q_u8({ b1, colours }, vld1q_u8(SecondB.index)));
		}
		else if constexpr (F.uv)
		{
			vst1q_u8(o + 16, vextq_u8(swapped, a1, 12));
			vst1q_u8(o + 28, firstB);
			vst1q_u8(o + 44, vextq_u8(colours, b1, 12));
		}
		else
		{
			vst1q_u8(o + 16, vdupq_n_u8(0));
			vst1q_u8(o + 28, firstB);
			vst1q_u8(o + 44, vdupq_n_u8(0));
		}
	}
}

// Room convert() may write past the vertices it counts, by four of them (Run)
constexpr size_t Slack = 5;

constexpr u32 EndOfStrip = 1 << 28;
constexpr u32 VertexParameter = 7u << 29;	// a parameter word is at least that: a vertex

// The data comes from another core and is long out of the caches, as is the room for the vertices: asked for this far ahead
constexpr size_t ReadAhead = 384;
constexpr size_t WriteAhead = 320;

static inline __attribute__((always_inline)) void prefetch(const u8 *data, size_t read, const Vertex *out, size_t written)
{
	for (size_t i = 0; i < read; i += 64)
		__builtin_prefetch(data + ReadAhead + i, 0);
	for (size_t i = 0; i < written; i += 64)
		__builtin_prefetch((const u8 *)out + WriteAhead + i, 1);
}

// The vertices from data to the end of their strip or of the data (whole vertices, one at least), to out on.
// Returns where the next begins in data; ended: the strip did.
template<u32 Type>
static const u8 *readStrip(const u8 *data, const u8 *end, Vertex *&out, Range& range, const Faces& faces, bool& ended)
{
	constexpr size_t Size = Formats[Type].size;
	const u8 * const last = end - Size;
	Vertex *o = out;
	Range r = range;
	uint8x16_t firstA, firstB;
	ended = false;
	do
	{
		const u8 *a = data;
		const bool two = a + Size <= last;
		const u8 *b = two ? a + Size : a;
		const uint8x16_t a0 = vld1q_u8(a), b0 = vld1q_u8(b);
		convert<Type>(a, b, a0, b0, o, faces, firstA, firstB);
		r.add((const u32 *)a, a0);
		data = a + Size;
		o++;
		if (*(const u32 *)a & EndOfStrip)
		{
			ended = true;
			break;
		}
		if (!two)
			break;
		r.add((const u32 *)b, b0);
		data = b + Size;
		o++;
		if (*(const u32 *)b & EndOfStrip)
		{
			ended = true;
			break;
		}
	} while (data <= last);
	range = r;
	out = o;
	return data;
}

//
// Strips by the run: those of a polygon follow each other in the data, and their vertices are converted four at a time
// wherever the strips end. The index is made from the bits that end them, without a branch.
//

// The index of four vertices, for each way strips can end among them: the vertices, after one that ends its strip the
// restart and, with Twice, the vertex after it once more (which turns the next strip's culling around)
template<bool Twice>
struct RunIndex
{
	static constexpr u32 Vectors = Twice ? 3 : 2;
	alignas(16) u8 shuffle[16][Vectors * 16];
	u8 length[16];

	constexpr RunIndex() : shuffle(), length()
	{
		for (u32 ends = 0; ends < 16; ends++)
		{
			u32 n = 0;
			const auto put = [&](u32 vertex) {
				for (u32 i = 0; i < 4; i++)
					shuffle[ends][n * 4 + i] = vertex == ~0u ? 255 : vertex * 4 + i;
				n++;
			};
			for (u32 i = 0; i < 4; i++)
			{
				put(i);
				if (ends & (1 << i))
				{
					put(~0u);
					if (Twice)
						put(i + 1);
				}
			}
			length[ends] = n;
			while (n < Vectors * 4)
				put(~0u);
		}
	}
};

struct Run
{
	const u8 *data;
	Vertex *vertices;
	u32 *index;
	bool open;			// the last strip goes on after data
	u32 depth;			// Range's
	bool suspect;
};

// The strips from r.data on, to what is no vertex or to where the data (up to end) has less than four left.
// first: the index of the first vertex. There are four at least.
template<u32 Type, bool Twice>
static inline __attribute__((always_inline)) void readRun(Run& r, const u8 *end, u32 first, const Faces& faces)
{
	static constexpr RunIndex<Twice> Index;
	static constexpr u32 Steps[4] = { 0, 1, 2, 3 };
	static constexpr u32 Weights[2][4] = { { 1, 2, 4, 8 }, { 16, 32, 64, 128 } };
	constexpr size_t Size = Formats[Type].size;
	const u8 *p = r.data;
	const u8 * const last = end - 4 * Size;
	Vertex *o = r.vertices;
	u32 *index = r.index;
	// inverted, so that what the shuffle leaves out comes out as the restart
	uint32x4_t inverted = vmvnq_u32(vaddq_u32(vdupq_n_u32(first), vld1q_u32(Steps)));
	uint32x4_t depth = vdupq_n_u32(r.depth);
	float32x4_t size = vdupq_n_f32(0.f);
	u32 ended = 0;		// the vertex before ended its strip
	for (;;)
	{
		prefetch(p, 4 * Size, o, 4 * sizeof(Vertex));
		const uint8x16_t a = vld1q_u8(p), b = vld1q_u8(p + Size), c = vld1q_u8(p + 2 * Size), d = vld1q_u8(p + 3 * Size);
		const uint32x4_t ab = vzip1q_u32(vreinterpretq_u32_u8(a), vreinterpretq_u32_u8(b));
		const uint32x4_t cd = vzip1q_u32(vreinterpretq_u32_u8(c), vreinterpretq_u32_u8(d));
		const uint32x4_t words = vreinterpretq_u32_u64(vzip1q_u64(vreinterpretq_u64_u32(ab), vreinterpretq_u64_u32(cd)));
		const uint32x4_t bits = vorrq_u32(vandq_u32(vtstq_u32(words, vdupq_n_u32(EndOfStrip)), vld1q_u32(Weights[0])),
				vandq_u32(vcltq_u32(words, vdupq_n_u32(VertexParameter)), vld1q_u32(Weights[1])));
		const u32 found = vaddvq_u32(bits);

		uint8x16_t firstA, firstB;
		convert<Type>(p, p + Size, a, b, o, faces, firstA, firstB);
		convert<Type>(p + 2 * Size, p + 3 * Size, c, d, o + 2, faces, firstA, firstB);

		const uint32x4_t zab = vzip2q_u32(vreinterpretq_u32_u8(a), vreinterpretq_u32_u8(b));
		const uint32x4_t zcd = vzip2q_u32(vreinterpretq_u32_u8(c), vreinterpretq_u32_u8(d));
		uint32x4_t z = vsubq_u32(vreinterpretq_u32_u64(vzip2q_u64(vreinterpretq_u64_u32(zab), vreinterpretq_u64_u32(zcd))),
				vdupq_n_u32(Range::DepthEnd));

		u32 ends = found & 15;
		const u8 *shuffle = Index.shuffle[ends];
		if constexpr (Twice)
		{
			const uint8x16x2_t eight { vreinterpretq_u8_u32(inverted), vreinterpretq_u8_u32(vsubq_u32(inverted, vdupq_n_u32(4))) };
			vst1q_u32(index, vmvnq_u32(vreinterpretq_u32_u8(vqtbl2q_u8(eight, vld1q_u8(shuffle)))));
			vst1q_u32(index + 4, vmvnq_u32(vreinterpretq_u32_u8(vqtbl2q_u8(eight, vld1q_u8(shuffle + 16)))));
			vst1q_u32(index + 8, vmvnq_u32(vreinterpretq_u32_u8(vqtbl2q_u8(eight, vld1q_u8(shuffle + 32)))));
		}
		else
		{
			const uint8x16_t four = vreinterpretq_u8_u32(inverted);
			vst1q_u32(index, vmvnq_u32(vreinterpretq_u32_u8(vqtbl1q_u8(four, vld1q_u8(shuffle)))));
			vst1q_u32(index + 4, vmvnq_u32(vreinterpretq_u32_u8(vqtbl1q_u8(four, vld1q_u8(shuffle + 16)))));
		}

		// what is no vertex ends the run where a strip would begin (inside one it is taken for a vertex)
		const u32 others = (ends << 1 | ended) & (found >> 4);
		if (__builtin_expect(others != 0, 0))
		{
			const u32 count = __builtin_ctz(others);
			ends &= (1 << count) - 1;
			// only the vertices before it count
			static constexpr u32 Masks[8] = { ~0u, ~0u, ~0u, ~0u, 0, 0, 0, 0 };
			const uint32x4_t mask = vld1q_u32(&Masks[4 - count]);
			depth = vmaxq_u32(depth, vandq_u32(z, mask));
			const auto add = [&](uint8x16_t position, const uint32x4_t lane) {
				size = vfmaq_n_f32(size, vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_u8(position), lane)), 1e14f);
			};
			add(a, vdupq_laneq_u32(mask, 0));
			add(b, vdupq_laneq_u32(mask, 1));
			add(c, vdupq_laneq_u32(mask, 2));
			index += count + __builtin_popcount(ends) * (1 + Twice);
			o += count;
			p += count * Size;
			ended = 1;
			break;
		}
		depth = vmaxq_u32(depth, z);
		size = vfmaq_n_f32(size, vreinterpretq_f32_u8(a), 1e14f);
		size = vfmaq_n_f32(size, vreinterpretq_f32_u8(b), 1e14f);
		size = vfmaq_n_f32(size, vreinterpretq_f32_u8(c), 1e14f);
		size = vfmaq_n_f32(size, vreinterpretq_f32_u8(d), 1e14f);
		index += Index.length[ends];
		inverted = vsubq_u32(inverted, vdupq_n_u32(4));
		o += 4;
		p += 4 * Size;
		ended = ends >> 3;
		if (p > last)
			break;
	}
	r.data = p;
	r.vertices = o;
	r.index = index;
	r.open = ended == 0;
	r.depth = vmaxvq_u32(depth);
	Range range(1.f);
	range.size = size;
	r.suspect = range.isSuspect();
}

//
// Translucent strips: each with what its vertices span
//

struct Bounds
{
	float32x4_t low = vdupq_n_f32(1e38f), high = vdupq_n_f32(-1e38f);
	uint32x4_t lowBits = vdupq_n_u32(~0u), highBits = vdupq_n_u32(0);

	// x, y, z and the base colour, its alpha on top
	void add(uint8x16_t first)
	{
		low = vminq_f32(low, vreinterpretq_f32_u8(first));
		high = vmaxq_f32(high, vreinterpretq_f32_u8(first));
		lowBits = vminq_u32(lowBits, vreinterpretq_u32_u8(first));
		highBits = vmaxq_u32(highBits, vreinterpretq_u32_u8(first));
	}
	// is x, y or z not a number or over 1e24
	bool isSuspect() const
	{
		const float32x4_t farthest = vmaxq_f32(vabsq_f32(low), vabsq_f32(high));
		const uint16x4_t within = vmovn_u32(vcltq_f32(farthest, vdupq_n_f32(1e24f)));
		return (~vget_lane_u64(vreinterpret_u64_u16(within), 0) & 0xffffffffffffull) != 0;
	}
};
// Has a vertex x, y or z that is not a number or huge: it is left out
static inline bool isInfinite(const Vertex& vtx)
{
	u32 x, y, z;
	memcpy(&x, &vtx.x, sizeof(x));
	memcpy(&y, &vtx.y, sizeof(y));
	memcpy(&z, &vtx.z, sizeof(z));
	// manic panic ghosts needs 1.0e25f for x and y
	constexpr u32 Limit = 0x69045951;	// 1e25f
	constexpr u32 LimitZ = 0x7dcca14b;	// 3.4e37f
	return (x & 0x7fffffff) > Limit || (y & 0x7fffffff) > Limit || (s32)z > (s32)LimitZ || z > 0xff800000;
}

// What the strip s (first, count, suspect) of these vertices spans, and the rest TranslucentStrip has of them
static inline void measure(TranslucentStrip& s, const Vertex *vertices)
{
	const Vertex *vtx = vertices + s.first;
	Bounds bounds;
	s.unbounded = false;
	if (!s.suspect)
		for (u32 i = 0; i < s.count; i++)
			bounds.add(vld1q_u8((const u8 *)&vtx[i]));
	else
	{
		uint32x4_t lowest = bounds.lowBits;
		for (u32 i = 0; i < s.count; i++)
		{
			const uint8x16_t first = vld1q_u8((const u8 *)&vtx[i]);
			lowest = vminq_u32(lowest, vreinterpretq_u32_u8(first));
			if (isInfinite(vtx[i]))
				s.unbounded = true;
			else
				bounds.add(first);
		}
		bounds.lowBits = vsetq_lane_u32(vgetq_lane_u32(lowest, 2), bounds.lowBits, 2);
	}
	vst1_f32(&s.x0, vget_low_f32(bounds.low));
	s.z0 = vgetq_lane_f32(bounds.low, 2);
	vst1_f32(&s.x1, vget_low_f32(bounds.high));
	s.z1 = vgetq_lane_f32(bounds.high, 2);
	s.depth = vgetq_lane_u32(bounds.lowBits, 2);
	s.alpha0 = vgetq_lane_u32(bounds.lowBits, 3) >> 24;
	s.alpha1 = vgetq_lane_u32(bounds.highBits, 3) >> 24;
}

// The strips from data on, each whole, to what is no vertex or to the one the data ends in (up to end). Returns where that is.
// first: the index of the first vertex; vertices: all of them, for that; depth: Range's
template<u32 Type>
static inline __attribute__((always_inline)) const u8 *readTranslucent(const u8 *data, const u8 *end, Vertex *vertices, Vertex *&out,
		TranslucentStrip *&strips, u32 poly, u32& depth, const Faces& faces)
{
	constexpr size_t Size = Formats[Type].size;
	const u8 * const last = end - Size;
	Vertex *o = out;
	TranslucentStrip *s = strips;
	u32 first = o - vertices;
	do
	{
		Vertex * const start = o;
		const u8 *p = data;
		Bounds bounds;
		bool ended = false;
		do
		{
			prefetch(p, 2 * Size, o, 2 * sizeof(Vertex));
			const u8 *a = p;
			const bool two = a + Size <= last;
			const u8 *b = two ? a + Size : a;
			uint8x16_t firstA, firstB;
			convert<Type>(a, b, vld1q_u8(a), vld1q_u8(b), o, faces, firstA, firstB);
			bounds.add(firstA);
			p = a + Size;
			o++;
			if (*(const u32 *)a & EndOfStrip)
			{
				ended = true;
				break;
			}
			if (!two)
				break;
			bounds.add(firstB);
			p = b + Size;
			o++;
			ended = (*(const u32 *)b & EndOfStrip) != 0;
		} while (!ended && p <= last);
		if (!ended)
		{
			o = start;
			break;
		}
		const u32 count = o - start;
		s->poly = poly;
		s->solidDepth = s->allSolid = false;
		// the lowest and the highest z as bits, then of the colour
		const uint64x2_t bits = vreinterpretq_u64_u32(vzip2q_u32(bounds.lowBits, bounds.highBits));
		const u64 z = vgetq_lane_u64(bits, 0), colour = vgetq_lane_u64(bits, 1);
		if (__builtin_expect(bounds.isSuspect(), 0))
		{
			s->first = first;
			s->count = count;
			s->suspect = true;
			measure(*s, vertices);
		}
		else
		{
			vst1q_u32(reinterpret_cast<u32 *>(&s->x0), vsetq_lane_u32(first, vreinterpretq_u32_f32(bounds.low), 3));
			vst1q_u32(reinterpret_cast<u32 *>(&s->x1), vsetq_lane_u32(count, vreinterpretq_u32_f32(bounds.high), 3));
			s->depth = (u32)z;
			s->alpha0 = (u32)colour >> 24;
			s->alpha1 = colour >> 56;
			s->suspect = s->unbounded = false;
		}
		if (u32 highest = z >> 32; __builtin_expect(highest < Range::DepthEnd, 1))
			depth = std::max(depth, highest - Range::DepthEnd);
		else
			for (const Vertex *vtx = start; vtx != o; vtx++)
			{
				memcpy(&highest, &vtx->z, sizeof(highest));
				depth = std::max(depth, highest - Range::DepthEnd);
			}
		s++;
		first += count;
		data = p;
	} while (data <= last && *(const u32 *)data >= VertexParameter);
	out = o;
	strips = s;
	return data;
}

//
// Index
//

// The room a strip's index may take
static inline size_t indexSize(u32 count) {
	return (size_t)count * 3 + 16;
}

// Every vertex of a strip. twice: the first again, which turns the strip's culling around.
// Writes up to 7 past them.
static inline u32 *indexWhole(u32 *out, u32 first, u32 count, bool twice)
{
	*out = first;
	out += twice;
	static constexpr u32 Steps[4] = { 0, 1, 2, 3 };
	uint32x4_t a = vaddq_u32(vdupq_n_u32(first), vld1q_u32(Steps));
	uint32x4_t b = vaddq_u32(a, vdupq_n_u32(4));
	const uint32x4_t eight = vdupq_n_u32(8);
	u32 * const end = out + count;
	do
	{
		vst1q_u32(out, a);
		vst1q_u32(out + 4, b);
		a = vaddq_u32(a, eight);
		b = vaddq_u32(b, eight);
		out += 8;
	} while (out < end);
	return end;
}

// A strip without its infinite vertices: what is left of it, in parts
static inline u32 *indexParts(u32 *out, const Vertex *verts, u32 first, u32 count, u32 cullMode, bool twice)
{
	int last_good_vtx = -1;
	for (u32 i = 0; i < count; i++)
	{
		if (isInfinite(verts[first + i]))
		{
			bool odd = i & 1;
			while (i < count - 1)
			{
				odd = !odd;
				if (!isInfinite(verts[first + i + 1]))
				{
					if (count - (i + 1) < 3)
						// skip remaining incomplete triangle
						i = count - 1;
					else
					{
						if (last_good_vtx >= 0)
							// reset the strip
							*out++ = ~0u;
						if (odd && cullMode >= 2)
							// repeat next vertex to get culling right
							twice = true;
					}
					break;
				}
				i++;
			}
		}
		else
		{
			last_good_vtx = first + i;
			if (twice)
			{
				*out++ = last_good_vtx;
				twice = false;
			}
			*out++ = last_good_vtx;
		}
	}
	return out;
}

static inline u32 *indexStrip(u32 *out, const rend_context& ctx, u32 first, u32 count, bool suspect, u32 cullMode, bool twice)
{
	if (count == 0)
		return out;
	if (suspect)
		return indexParts(out, ctx.verts.data(), first, count, cullMode, twice);
	return indexWhole(out, first, count, twice);
}

}
