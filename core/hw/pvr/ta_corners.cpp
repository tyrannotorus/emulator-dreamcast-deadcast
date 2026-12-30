// Part of Deadcast, written by tyrannotorus: https://github.com/tyrannotorus/emulator-dreamcast-deadcast
//
// The polygons' corners, put where the GPU rounds them to, with the depth their polygon has there.
//
// The Brick's GPU (PowerVR GE8300) rounds corners to 1/16 pixel but keeps the depth they came with, which tilts the
// polygon: far away, where depth changes fast from line to line, by more than what lies between a surface and the one
// just under it, and the lower one shows (NFL 2K2: the ground through the turf, in bands that change with the camera).
// Here each corner goes to its 1/16 itself and its depth along its triangle's plane, so the GPU has nothing left to round.
// Triangles that reach far out of the picture are cut (what is left of the error grows with their size); those with
// nothing in it are left out.
#include "ta_ctx.h"
#include "cfg/option.h"
#include <arm_neon.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace
{

constexpr float Margin = 1.f;		// pixels around the picture: a triangle beyond is not drawn
constexpr float Reach = 256.f;		// and that far out one is cut

// Where a vertex is in 1/16 pixels: x * scaleX + shiftX
struct Grid
{
	float scaleX, shiftX, scaleY, shiftY;
	// and back, a quarter of a step on: it is rounded to the step whether that is done to the nearest or down
	float backX, offsetX, backY, offsetY;
	struct Sides {
		float x0, x1, y0, y1;
	} picture, reach;

	Sides around(int width, int height, float pixels) const
	{
		return { (-pixels * 16 - shiftX) * backX, ((width + pixels) * 16 - shiftX) * backX,
				(-pixels * 16 - shiftY) * backY, ((height + pixels) * 16 - shiftY) * backY };
	}
};

// A vertex with what is linear on the screen: its colours, u and v times z
struct Corner
{
	double x, y, z;
	double a[10];
};

// A vertex: the sides of the picture it is out on, and if it is out of reach
enum { Left = 1, Right = 2, Above = 4, Below = 8, Out = 15, Far = 16, NotPlaced = 0xff };

struct Row
{
	float32x4_t x, y, z;
};

// What placeStrip needs of the grid, in registers
struct Steps
{
	float32x4_t scale, shiftX, shiftY, back, offsetX, offsetY;	// scale and back: x in lane 0, y in lane 1
	float32x4_t x0, x1, y0, y1, middleX, middleY, reachX, reachY;

	explicit Steps(const Grid& g)
	{
		scale = vsetq_lane_f32(g.scaleY, vdupq_n_f32(g.scaleX), 1);
		back = vsetq_lane_f32(g.backY, vdupq_n_f32(g.backX), 1);
		shiftX = vdupq_n_f32(g.shiftX);
		shiftY = vdupq_n_f32(g.shiftY);
		offsetX = vdupq_n_f32(g.offsetX);
		offsetY = vdupq_n_f32(g.offsetY);
		x0 = vdupq_n_f32(g.picture.x0);
		x1 = vdupq_n_f32(g.picture.x1);
		y0 = vdupq_n_f32(g.picture.y0);
		y1 = vdupq_n_f32(g.picture.y1);
		middleX = vdupq_n_f32((g.reach.x0 + g.reach.x1) / 2);
		middleY = vdupq_n_f32((g.reach.y0 + g.reach.y1) / 2);
		reachX = vdupq_n_f32((g.reach.x1 - g.reach.x0) / 2);
		reachY = vdupq_n_f32((g.reach.y1 - g.reach.y0) / 2);
	}
};

inline float32x4_t lowHalves(float32x4_t a, float32x4_t b) {
	return vreinterpretq_f32_u64(vzip1q_u64(vreinterpretq_u64_f32(a), vreinterpretq_u64_f32(b)));
}
inline float32x4_t highHalves(float32x4_t a, float32x4_t b) {
	return vreinterpretq_f32_u64(vzip2q_u64(vreinterpretq_u64_f32(a), vreinterpretq_u64_f32(b)));
}

// The vertices of a strip (three at least), four at a time: each on the plane of itself and the two before it, the first
// two on that of the first triangle. outside: where they are. Returns that of all of them, a byte for each of four.
// Reads up to three vertices past them.
inline u32 placeStrip(Vertex *v, u32 count, const Steps& s, u8 *outside)
{
	Row before {};
	u32 all = 0;
	for (u32 done = 0; done < count; done += 4, v += 4, outside += 4)
	{
		const float32x4_t q0 = vld1q_f32(&v[0].x), q1 = vld1q_f32(&v[1].x), q2 = vld1q_f32(&v[2].x), q3 = vld1q_f32(&v[3].x);
		const float32x4_t xy01 = vzip1q_f32(q0, q1), xy23 = vzip1q_f32(q2, q3), zc01 = vzip2q_f32(q0, q1), zc23 = vzip2q_f32(q2, q3);
		const Row p { lowHalves(xy01, xy23), highHalves(xy01, xy23), lowHalves(zc01, zc23) };
		const float32x4_t colour = highHalves(zc01, zc23);

		// the corners a, b and c of the triangle of each
		Row a, b, c;
		if (done == 0)
		{
			const auto first = [](float32x4_t q, float32x4_t& a, float32x4_t& b, float32x4_t& c) {
				a = vextq_f32(vdupq_laneq_f32(q, 0), q, 2);						// 0 0 0 1
				b = vextq_f32(vdupq_laneq_f32(q, 1), vextq_f32(q, q, 1), 2);	// 1 1 1 2
				c = vextq_f32(vdupq_laneq_f32(q, 2), vextq_f32(q, q, 2), 2);	// 2 2 2 3
			};
			first(p.x, a.x, b.x, c.x);
			first(p.y, a.y, b.y, c.y);
			first(p.z, a.z, b.z, c.z);
		}
		else
		{
			a = { vextq_f32(before.x, p.x, 2), vextq_f32(before.y, p.y, 2), vextq_f32(before.z, p.z, 2) };
			b = { vextq_f32(before.x, p.x, 3), vextq_f32(before.y, p.y, 3), vextq_f32(before.z, p.z, 3) };
			c = p;
		}
		before = p;

		const float32x4_t ax = vsubq_f32(a.x, c.x), ay = vsubq_f32(a.y, c.y), az = vsubq_f32(a.z, c.z);
		const float32x4_t bx = vsubq_f32(b.x, c.x), by = vsubq_f32(b.y, c.y), bz = vsubq_f32(b.z, c.z);
		const float32x4_t ux = vfmaq_laneq_f32(s.shiftX, p.x, s.scale, 0), uy = vfmaq_laneq_f32(s.shiftY, p.y, s.scale, 1);
		const float32x4_t rx = vrndnq_f32(ux), ry = vrndnq_f32(uy);
		const float32x4_t slopeX = vfmsq_f32(vmulq_f32(az, by), bz, ay), slopeY = vfmsq_f32(vmulq_f32(ax, bz), bx, az);
		const float32x4_t area = vfmsq_f32(vmulq_f32(ax, by), bx, ay);
		const float32x4_t moved = vfmaq_f32(vmulq_f32(slopeX, vmulq_laneq_f32(vsubq_f32(rx, ux), s.back, 0)),
				slopeY, vmulq_laneq_f32(vsubq_f32(ry, uy), s.back, 1));
		const float32x4_t dz = vdivq_f32(moved, area);
		const float32x4_t sum = vaddq_f32(p.z, dz);
		// (a triangle of no area has no plane)
		const uint32x4_t good = vandq_u32(vcleq_f32(vabsq_f32(dz), vaddq_f32(vabsq_f32(az), vabsq_f32(bz))), vcgtzq_f32(sum));
		const float32x4_t x = vfmaq_laneq_f32(s.offsetX, rx, s.back, 0), y = vfmaq_laneq_f32(s.offsetY, ry, s.back, 1);
		const float32x4_t z = vbslq_f32(good, sum, p.z);

		uint32x4_t out = vandq_u32(vcltq_f32(p.x, s.x0), vdupq_n_u32(Left));
		out = vorrq_u32(out, vandq_u32(vcgtq_f32(p.x, s.x1), vdupq_n_u32(Right)));
		out = vorrq_u32(out, vandq_u32(vcltq_f32(p.y, s.y0), vdupq_n_u32(Above)));
		out = vorrq_u32(out, vandq_u32(vcgtq_f32(p.y, s.y1), vdupq_n_u32(Below)));
		const uint32x4_t far = vorrq_u32(vcagtq_f32(vsubq_f32(p.x, s.middleX), s.reachX), vcagtq_f32(vsubq_f32(p.y, s.middleY), s.reachY));
		out = vorrq_u32(out, vandq_u32(far, vdupq_n_u32(Far)));
		const uint16x4_t narrow = vmovn_u32(out);
		u32 bytes = vget_lane_u32(vreinterpret_u32_u8(vmovn_u16(vcombine_u16(narrow, narrow))), 0);

		const float32x4_t xy0 = vzip1q_f32(x, y), xy1 = vzip2q_f32(x, y), zc0 = vzip1q_f32(z, colour), zc1 = vzip2q_f32(z, colour);
		vst1q_f32(&v[0].x, lowHalves(xy0, zc0));
		const u32 left = count - done;
		if (left >= 4)
		{
			vst1q_f32(&v[1].x, highHalves(xy0, zc0));
			vst1q_f32(&v[2].x, lowHalves(xy1, zc1));
			vst1q_f32(&v[3].x, highHalves(xy1, zc1));
			memcpy(outside, &bytes, sizeof(bytes));
		}
		else
		{
			if (left >= 2)
				vst1q_f32(&v[1].x, highHalves(xy0, zc0));
			if (left >= 3)
				vst1q_f32(&v[2].x, lowHalves(xy1, zc1));
			u32 others;
			memcpy(&others, outside, sizeof(others));
			const u32 mask = (1u << (left * 8)) - 1;
			bytes &= mask;
			others = (others & ~mask) | bytes;
			memcpy(outside, &others, sizeof(others));
		}
		all |= bytes;
	}
	return all;
}

Corner cornerOf(const Vertex& v, const Vertex& colours)
{
	Corner c { v.x, v.y, v.z, {} };
	c.a[0] = v.u * c.z;
	c.a[1] = v.v * c.z;
	for (int i = 0; i < 4; i++)
	{
		c.a[2 + i] = colours.col[i] * c.z;
		c.a[6 + i] = colours.spc[i] * c.z;
	}
	return c;
}

// The corners of the triangle in c cut to what is in reach: how many there are
int cut(Corner *c, const Grid::Sides& g)
{
	int count = 3;
	Corner out[8];
	for (int side = Left; side <= Below && count > 0; side <<= 1)
	{
		const auto inside = [&](const Corner& p) {
			return side == Left ? p.x - g.x0 : side == Right ? g.x1 - p.x : side == Above ? p.y - g.y0 : g.y1 - p.y;
		};
		int n = 0;
		for (int i = 0; i < count; i++)
		{
			const Corner& p = c[i];
			const Corner& q = c[i + 1 == count ? 0 : i + 1];
			const double dp = inside(p), dq = inside(q);
			if (dp >= 0)
				out[n++] = p;
			if ((dp >= 0) == (dq >= 0))
				continue;
			const double t = dp / (dp - dq);
			Corner& m = out[n++];
			m.x = p.x + (q.x - p.x) * t;
			m.y = p.y + (q.y - p.y) * t;
			m.z = p.z + (q.z - p.z) * t;
			for (size_t k = 0; k < std::size(m.a); k++)
				m.a[k] = p.a[k] + (q.a[k] - p.a[k]) * t;
		}
		count = n;
		std::copy(out, out + n, c);
	}
	return count;
}

// The part of a triangle in reach, its corners placed, as vertices and an index of its own
u32 *addTriangle(rend_context& ctx, u32 *index, const Vertex& a, const Vertex& b, const Vertex& c, bool flat, const Grid& g)
{
	Corner corners[8] { cornerOf(a, flat ? c : a), cornerOf(b, flat ? c : b), cornerOf(c, c) };
	const double ax = corners[0].x - corners[2].x, ay = corners[0].y - corners[2].y, az = corners[0].z - corners[2].z;
	const double bx = corners[1].x - corners[2].x, by = corners[1].y - corners[2].y, bz = corners[1].z - corners[2].z;
	const double area = ax * by - bx * ay;
	if (area == 0)
		return index;
	const double slopeX = (az * by - bz * ay) / area, slopeY = (ax * bz - bx * az) / area;
	const double range = std::fabs(az) + std::fabs(bz);
	const int count = cut(corners, g.reach);
	if (count < 3)
		return index;

	const u32 first = ctx.verts.size();
	Vertex *v = ctx.verts.room(count);
	for (int i = 0; i < count; i++, v++)
	{
		const Corner& p = corners[i];
		// (the triangle's corners are placed already: a quarter of a step past where they are)
		const double ux = p.x * g.scaleX + g.shiftX - 0.25, uy = p.y * g.scaleY + g.shiftY - 0.25;
		const double rx = std::floor(ux + 0.5), ry = std::floor(uy + 0.5);
		const double dz = slopeX * (rx - ux) * g.backX + slopeY * (ry - uy) * g.backY;
		v->x = (float)(rx * g.backX + g.offsetX);
		v->y = (float)(ry * g.backY + g.offsetY);
		v->z = (float)(std::fabs(dz) <= range && p.z + dz > 0 ? p.z + dz : p.z);
		const double w = p.z != 0 ? 1 / p.z : 0;
		v->u = (float)(p.a[0] * w);
		v->v = (float)(p.a[1] * w);
		for (int k = 0; k < 4; k++)
		{
			v->col[k] = (u8)std::clamp(p.a[2 + k] * w + 0.5, 0.0, 255.0);
			v->spc[k] = (u8)std::clamp(p.a[6 + k] * w + 0.5, 0.0, 255.0);
		}
	}
	ctx.verts.setEnd(v);
	// a strip around it: 0, 1, last, 2, last but one...
	*index++ = first;
	for (int low = 1, high = count - 1; low <= high; low++, high--)
	{
		*index++ = first + low;
		if (low != high)
			*index++ = first + high;
	}
	*index++ = ~0u;
	return index;
}

// A polygon with strips that go out of the picture, in a new part of the index: without the triangles that have nothing
// in it, and with those out of reach cut
void cutPolygon(rend_context& ctx, PolyParam& pp, const u8 *outside, const Grid& g)
{
	// (7 corners and a restart for a triangle at the most)
	u32 *index = ctx.idx.room((size_t)pp.count * 8 + 8);
	u32 * const begin = index;
	const u32 *in = &ctx.idx[pp.first];
	const u32 * const end = in + pp.count;
	const bool flat = !pp.pcw.Gouraud;
	pp.noVertices();
	const auto uses = [&pp](u32 low, u32 high) {
		pp.lowest = std::min(pp.lowest, low);
		pp.highest = std::max(pp.highest, high);
	};
	while (in < end)
	{
		const u32 * const strip = in;
		u32 sides = 0;
		for (; in < end && *in != ~0u; in++)
			sides |= outside[*in];
		if (sides == 0)
		{
			std::copy(strip, in, index);
			pp.addVertices(index, index + (in - strip));
			index += in - strip;
			*index++ = ~0u;
		}
		else
		{
			bool open = false;		// the index ends with the triangle before
			for (const u32 *t = strip; t + 2 < in; t++)
			{
				const u32 a = t[0], b = t[1], c = t[2];
				const u32 any = outside[a] | outside[b] | outside[c];
				if (a == b || b == c || a == c || (outside[a] & outside[b] & outside[c] & Out) != 0 || (any & Far) != 0)
				{
					if (open)
						*index++ = ~0u;
					open = false;
					if (a == b || b == c || a == c || (outside[a] & outside[b] & outside[c] & Out) != 0)
						continue;
					const u32 first = ctx.verts.size();
					const bool odd = (t - strip) & 1;
					const Vertex va = ctx.verts[odd ? b : a], vb = ctx.verts[odd ? a : b], vc = ctx.verts[c];
					index = addTriangle(ctx, index, va, vb, vc, flat, g);
					if (ctx.verts.size() != first)
						uses(first, ctx.verts.size() - 1);
					continue;
				}
				if (!open)
				{
					// (the first again turns an odd one the right way around)
					*index = a;
					index += (t - strip) & 1;
					*index++ = a;
					*index++ = b;
					uses(std::min(a, b), std::max(a, b));
					open = true;
				}
				*index++ = c;
				uses(c, c);
			}
			if (open)
				*index++ = ~0u;
		}
		in++;
	}
	if (index != begin)
		index--;
	pp.first = begin - ctx.idx.data();
	pp.count = index - begin;
	ctx.idx.setEnd(index);
}

}

void placeCorners(rend_context& ctx, const glm::mat4& viewport, int width, int height)
{
	Grid g;
	g.scaleX = viewport[0][0] * 16;
	g.shiftX = viewport[3][0] * 16;
	g.scaleY = viewport[1][1] * 16;
	g.shiftY = viewport[3][1] * 16;
	g.backX = 1 / g.scaleX;
	g.offsetX = (0.25f - g.shiftX) / g.scaleX;
	g.backY = 1 / g.scaleY;
	g.offsetY = (0.25f - g.shiftY) / g.scaleY;
	g.picture = g.around(width, height, Margin);
	g.reach = g.around(width, height, Reach);

	static thread_local std::vector<u8> outside;
	const u32 count = ctx.verts.size();
	ctx.verts.room(4);
	outside.assign(count + 8, NotPlaced);
	const Steps steps(g);

	const auto placePolygons = [&](PolyParam *polys, u32 number) {
		for (PolyParam *p = polys; p != polys + number; p++)
		{
			PolyParam& pp = *p;
			const u32 *in = &ctx.idx[pp.first];
			const u32 * const end = in + pp.count;
			Vertex * const v = ctx.verts.data();
			u32 sides = 0;
			while (in < end)
			{
				// its vertices follow each other (the first may be there twice)
				const u32 first = *in;
				u32 last = first;
				for (; in < end && *in != ~0u; in++)
					last = *in;
				in++;
				if (first == ~0u || last - first < 2)
					continue;
				__builtin_prefetch(v + last + 24, 1);
				__builtin_prefetch((const char *)(v + last + 24) + 64, 1);
				if (outside[first] == NotPlaced)
					sides |= placeStrip(v + first, last - first + 1, steps, &outside[first]);
				else
					sides = ~0u;
			}
			if (sides != 0)
				cutPolygon(ctx, pp, outside.data(), g);
		}
	};
	placePolygons(ctx.global_param_op.data(), ctx.global_param_op.size());
	placePolygons(ctx.global_param_pt.data(), ctx.global_param_pt.size());
	u32 first = 0;
	for (const RenderPass& pass : ctx.render_passes)
	{
		PolyParam * const polys = ctx.global_param_tr.data() + first;
		const u32 number = pass.tr_count - first;
		first = pass.tr_count;
		if (!pass.autosort || config::PerStripSorting)
			placePolygons(polys, number);
		else
			// their triangles are sorted one by one: they are strips of vertices, and the index has the triangles
			// (sortTriangles). Placed, but none is cut
			for (const PolyParam *pp = polys; pp != polys + number; pp++)
				if (pp->count >= 3 && outside[pp->first] == NotPlaced)
					placeStrip(&ctx.verts[pp->first], pp->count, steps, &outside[pp->first]);
	}
}
