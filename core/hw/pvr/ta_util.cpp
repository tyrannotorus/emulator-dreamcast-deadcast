// From Flycast, changed for Deadcast by tyrannotorus since 2026-10-30: https://github.com/tyrannotorus/emulator-dreamcast-deadcast
// Changes: Copyright 2026 tyrannotorus
/*
	Copyright 2022 flyinghead

	This file is part of Flycast.

    Flycast is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    Flycast is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with Flycast.  If not, see <https://www.gnu.org/licenses/>.
 */
#include "ta_ctx.h"
#include "ta_strips.h"
#include "pvr_mem.h"
#include "rend/TexCache.h"
#include "cfg/option.h"
#include "deadcast/device.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>
#include <glm/glm.hpp>
#include <glm/gtc/type_ptr.hpp>

using strips::isInfinite;

struct IndexTrig
{
	IndexTrig() = default;
	IndexTrig(u32 pid, u32 v0, u32 v1, u32 v2) : pid(pid), z(0) {
		vid[0] = v0;
		vid[1] = v1;
		vid[2] = v2;
	}

	u32 vid[3];
	u32 pid;
	f32 z;
};

static float minZ(const Vertex *v, const u32 *mod)
{
	return std::min(std::min(v[mod[0]].z, v[mod[1]].z), v[mod[2]].z);
}

static bool operator<(const IndexTrig& left, const IndexTrig& right)
{
	return left.z < right.z;
}

static float getProjectedZ(const Vertex *v, const float *mat)
{
	// -1 / z
	return -1 / (mat[2] * v->x + mat[1 * 4 + 2] * v->y + mat[2 * 4 + 2] * v->z + mat[3 * 4 + 2]);
}

void sortTriangles(rend_context& ctx, RenderPass& pass, const RenderPass& previousPass)
{
	int first = previousPass.tr_count;
	int count = pass.tr_count - first;
	if (count == 0)
		return;

	const PolyParam * const pp_base = &ctx.global_param_tr[first];
	const PolyParam * const pp_end = pp_base + count;

	//make lists of all triangles, with their pid and vid
	static std::vector<IndexTrig> triangleList;

	int vtx_count = ctx.verts.size() - pp_base->first;
	triangleList.reserve(vtx_count);
	triangleList.clear();

	for (const PolyParam *pp = pp_base; pp != pp_end; pp++)
	{
		if (pp->count < 3)
			continue;

		const Vertex *v0 = &ctx.verts[pp->first];
		const Vertex *v1 = &ctx.verts[pp->first + 1];
		float z0 = 0, z1 = 0;

		if (pp->isNaomi2())
		{
			z0 = getProjectedZ(v0, ctx.matrices[pp->mvMatrix].mat);
			z1 = getProjectedZ(v1, ctx.matrices[pp->mvMatrix].mat);
		}
		else if (pp->suspect)
		{
			if (isInfinite(*v0))
				v0 = nullptr;
			if (isInfinite(*v1))
				v1 = nullptr;
		}
		for (u32 i = 2; i < pp->count; i++)
		{
			const Vertex *v2 = &ctx.verts[pp->first + i];
			if (pp->suspect && !pp->isNaomi2() && isInfinite(*v2))
				v2 = nullptr;
			if (v0 != nullptr && v1 != nullptr && v2 != nullptr)
			{
				triangleList.emplace_back((u32)(pp - pp_base),
						(u32)(v0 - &ctx.verts[0]), (u32)(v1 - &ctx.verts[0]), (u32)(v2 - &ctx.verts[0]));
				if (pp->isNaomi2())
				{
					float z2 = getProjectedZ(v2, ctx.matrices[pp->mvMatrix].mat);
					triangleList.back().z = std::min(z0, std::min(z1, z2));
					z0 = z1;
					z1 = z2;
				}
				else
				{
					triangleList.back().z = minZ(&ctx.verts[0], triangleList.back().vid);
				}
			}
			if (i & 1)
				v1 = v2;
			else
				v0 = v2;
		}
	}

	//sort them
	std::stable_sort(triangleList.begin(), triangleList.end());

	//Merge pids/draw cmds if two different pids are actually equal
	for (size_t k = 1; k < triangleList.size(); k++)
		if (triangleList[k].pid != triangleList[k - 1].pid)
		{
			const PolyParam& curPoly = pp_base[triangleList[k].pid];
			const PolyParam& prevPoly = pp_base[triangleList[k - 1].pid];
			if (curPoly.equivalentIgnoreCullingDirection(prevPoly)
					&& (curPoly.isp.CullMode < 2 || curPoly.isp.CullMode == prevPoly.isp.CullMode))
				triangleList[k].pid = triangleList[k - 1].pid;
		}

	//re-assemble them into drawing commands

	int idx = -1;
	int idxSize = ctx.idx.size();

	for (size_t i = 0; i < triangleList.size(); i++)
	{
		int pid = triangleList[i].pid;
		u32* midx = triangleList[i].vid;

		u32 *out = ctx.idx.room(3);
		memcpy(out, midx, 3 * sizeof(u32));
		ctx.idx.setEnd(out + 3);

		if (idx != pid)
		{
			SortedTriangle cur = { (u32)(&pp_base[pid] - &ctx.global_param_tr[0]), (u32)(idxSize + i * 3), 0 };

			if (idx != -1)
			{
				SortedTriangle& last = ctx.sortedTriangles.back();
				last.count = cur.first - last.first;
			}

			ctx.sortedTriangles.push_back(cur);
			idx = pid;
		}
	}

	if (!triangleList.empty())
	{
		SortedTriangle& last = ctx.sortedTriangles.back();
		last.count = idxSize + triangleList.size() * 3 - last.first;
	}
	else
	{
		// Add a dummy one to signal we're using sorted triangles
		ctx.sortedTriangles.push_back({ (u32)(&pp_base[0] - &ctx.global_param_tr[0]), 0, 0});
	}
	pass.sorted_tr_count = ctx.sortedTriangles.size();

#if PRINT_SORT_STATS
	printf("Reassembled into %d from %d\n", (int)ctx.sortedTriangles.size(), pp_end - pp_base);
#endif
}

//
// Translucent lists (buildTranslucent). A list is as many short strips, and what is asked of one is what its vertices span
// and how its polygon is drawn. So a strip is a small record (TranslucentStrip) that stays where it is, a polygon's state is
// worked out once for all its strips (PolyState), and what is sorted and grouped is the strips' numbers.
//
namespace
{
struct PolyState
{
	u32 key;		// the same but for the low two bits: equivalentIgnoreCullingDirection. Those: the cull mode
	u8 solid;		// markSolid
	bool naomi2;
};
Storage<PolyState> polyStates;
Storage<u32> order;		// the strips in the order they are drawn in

constexpr u8 SolidAlpha = 254;	// games' own full alpha is often that
enum : u8 {
	CanBeSolid = 1,			// a pixel can hide what is behind it: its alpha 1, and nothing of the background kept then
	CanBeSolidByAlpha = 2,	// if the vertices' alpha gets to SolidAlpha
	AllSolid = 4,			// every pixel is so
	AllSolidByAlpha = 8,	// if the vertices' alpha is nowhere below SolidAlpha
};

u8 solidity(const PolyParam& pp)
{
	if (pp.isp.ZWriteDis || pp.tsp.SrcSelect || pp.tsp.DstSelect
			|| (pp.tsp.DstInstr != 0 && pp.tsp.DstInstr != 5)		// zero, 1 - source alpha
			|| pp.tsp.FogCtrl == 3
			|| (pp.pcw.Texture && pp.tsp.FilterMode > 1 && pp.tcw.MipMapped))	// a trilinear pass
		return 0;
	// the alpha: the texture's, the vertices', or both
	const bool textureAlpha = pp.pcw.Texture && pp.tsp.ShadInstr != 2 && !pp.tsp.IgnoreTexA && pp.tcw.PixelFmt != PixelBumpMap;
	const bool vertexAlpha = pp.tsp.UseAlpha && !(pp.pcw.Texture && pp.tsp.ShadInstr < 2);
	if (textureAlpha && pp.texture != nullptr && !pp.texture->anySolidTexel)
		return 0;
	u8 solid = CanBeSolid | (vertexAlpha ? CanBeSolidByAlpha : 0);
	if (pp.tsp.ColorClamp)
		return solid;
	if (pp.pcw.Texture)
	{
		if (pp.tcw.PixelFmt == PixelBumpMap)
			return solid;
		if (pp.tsp.ShadInstr != 2 && !pp.tsp.IgnoreTexA && (pp.texture == nullptr || !pp.texture->solidTexels))
			return solid;
		if (pp.tsp.ShadInstr < 2)
			return solid | AllSolid;
	}
	return solid | AllSolid | (pp.tsp.UseAlpha ? AllSolidByAlpha : 0);
}

void describe(const std::vector<PolyParam>& polys)
{
	static std::vector<u32> table;	// polygons by their hash, plus 1
	const u32 n = polys.size();
	u32 bits = 6;
	while ((1u << bits) < n * 2)
		bits++;
	table.assign(1u << bits, 0);
	PolyState *states = (polyStates.clear(), polyStates.room(n));
	polyStates.setEnd(states + n);
	for (u32 i = 0; i < n; i++)
	{
		const PolyParam& pp = polys[i];
		u32 same = i;
		if (i != 0 && pp.equivalentIgnoreCullingDirection(polys[i - 1]))
			same = states[i - 1].key >> 2;
		else
		{
			u32 at = pp.equivalenceHash() >> (64 - bits);
			for (; table[at] != 0; at = (at + 1) & ((1u << bits) - 1))
				if (polys[table[at] - 1].equivalentIgnoreCullingDirection(pp))
				{
					same = table[at] - 1;
					break;
				}
			if (same == i)
				table[at] = i + 1;
		}
		states[i] = { same << 2 | pp.isp.CullMode, solidity(pp), pp.isNaomi2() };
	}
}
}

// Deadcast: the PowerVR sorts translucent polygons per pixel. Sorting strips by their farthest point
// misplaces a large receding plane (NHL 2K2's ice), drawing it over what lies beneath it. So the
// largest translucent plane receding from the camera goes after the strips wholly behind it on the
// screen and before the others; strips on the plane keep their order with it.
namespace
{
struct ScreenPlane
{
	double a = 0, b = 0, c = 0;	// 1/w = a x + b y + c

	double z(double x, double y) const {
		return a * x + b * y + c;
	}
	// from the three vertices of v spanning the largest triangle on the screen
	bool fit(const Vertex *v, u32 count)
	{
		double best = 0;
		const Vertex *p0 = &v[0], *p1 = nullptr, *p2 = nullptr;
		for (u32 i = 1; i < count; i++)
			for (u32 j = i + 1; j < count; j++)
			{
				double area = std::abs(((double)v[i].x - p0->x) * ((double)v[j].y - p0->y) - ((double)v[j].x - p0->x) * ((double)v[i].y - p0->y));
				if (area > best)
				{
					best = area;
					p1 = &v[i];
					p2 = &v[j];
				}
			}
		if (best < 1.0)
			return false;
		// solve [x y 1] [a b c]' = z for the three points
		const double x0 = p0->x, y0 = p0->y, z0 = p0->z;
		const double x1 = p1->x - x0, y1 = p1->y - y0, z1 = p1->z - z0;
		const double x2 = p2->x - x0, y2 = p2->y - y0, z2 = p2->z - z0;
		const double det = x1 * y2 - x2 * y1;
		if (std::abs(det) < 1e-9)
			return false;
		a = (z1 * y2 - z2 * y1) / det;
		b = (x1 * z2 - x2 * z1) / det;
		c = z0 - a * x0 - b * y0;
		return true;
	}
	// where the vertex is, relative to the plane: -1 behind (farther), 0 on it, 1 in front
	int side(const Vertex& v) const
	{
		const double pz = z(v.x, v.y);
		const double tolerance = 1e-3 * std::max(std::abs(pz), std::abs((double)v.z)) + 1e-7;
		if (v.z < pz - tolerance)
			return -1;
		if (v.z > pz + tolerance)
			return 1;
		return 0;
	}
};

double screenArea(float x0, float y0, float x1, float y1)
{
	const double w = std::min(x1, 640.f) - std::max(x0, 0.f);
	const double h = std::min(y1, 480.f) - std::max(y0, 0.f);
	return w > 0 && h > 0 ? w * h : 0;
}

double screenArea(const Vertex *v, u32 count)
{
	float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
	for (u32 i = 0; i < count; i++)
	{
		x0 = std::min(x0, v[i].x);
		x1 = std::max(x1, v[i].x);
		y0 = std::min(y0, v[i].y);
		y1 = std::max(y1, v[i].y);
	}
	return screenArea(x0, y0, x1, y1);
}
}

static void placeLargestPlane(const Storage<TranslucentStrip>& strips, const rend_context& ctx)
{
	// the largest strip on the screen that is a plane going away from the camera (1/w a quarter more
	// at its nearest than at its farthest), as large as a quarter of the screen
	ScreenPlane plane;
	double largest = 640 * 480 / 4;
	bool found = false;
	const u32 n = order.size();
	for (u32 k = 0; k < n; k++)
	{
		const TranslucentStrip& s = strips[order[k]];
		if (s.count < 3 || polyStates[s.poly].naomi2)
			continue;
		const Vertex *v = &ctx.verts[s.first];
		const double area = s.suspect ? screenArea(v, s.count) : screenArea(s.x0, s.y0, s.x1, s.y1);
		if (area <= largest)
			continue;
		float nearest = v[0].z, farthest = v[0].z;
		for (u32 i = 1; i < s.count; i++)
		{
			nearest = std::max(nearest, v[i].z);
			farthest = std::min(farthest, v[i].z);
		}
		if (!(farthest > 0 && nearest > farthest * 1.25f))
			continue;
		ScreenPlane candidate;
		if (!candidate.fit(v, s.count))
			continue;
		bool flat = true;
		for (u32 i = 0; i < s.count && flat; i++)
			flat = candidate.side(v[i]) == 0;
		if (!flat)
			continue;
		plane = candidate;
		largest = area;
		found = true;
	}
	if (!found)
		return;
	// behind it: every vertex behind; on it: every vertex on it; the rest is in front
	const auto where = [&](const TranslucentStrip& s) {
		if (s.count == 0 || polyStates[s.poly].naomi2)
			return 1;
		const Vertex *v = &ctx.verts[s.first];
		const int side = plane.side(v[0]);
		for (u32 i = 1; i < s.count && side <= 0; i++)
			if (plane.side(v[i]) != side)
				return 1;
		return side;
	};
	static Storage<u32> on, before;
	on.clear();
	before.clear();
	u32 *behind = order.data(), *nextOn = on.room(n), *nextBefore = before.room(n);
	for (u32 k = 0; k < n; k++)
	{
		const u32 strip = order[k];
		const int side = where(strips[strip]);
		if (side < 0)
			*behind++ = strip;
		else if (side == 0)
			*nextOn++ = strip;
		else
			*nextBefore++ = strip;
	}
	behind = std::copy(on.data(), nextOn, behind);
	std::copy(before.data(), nextBefore, behind);
}

// The order of the keys, which are different all of them: by the byte from the lowest up, once there are many
static u64 *sortKeys(u64 *keys, u64 *spare, u32 n)
{
	if (n <= 96)
	{
		for (u32 i = 1; i < n; i++)
		{
			const u64 key = keys[i];
			u32 at = i;
			for (; at != 0 && keys[at - 1] > key; at--)
				keys[at] = keys[at - 1];
			keys[at] = key;
		}
		return keys;
	}
	// (the low half, the strip's number, is in order as they come)
	u32 counts[4][256] {};
	for (u32 i = 0; i < n; i++)
	{
		const u32 key = keys[i] >> 32;
		counts[0][key & 255]++;
		counts[1][(key >> 8) & 255]++;
		counts[2][(key >> 16) & 255]++;
		counts[3][key >> 24]++;
	}
	for (u32 digit = 0; digit < 4; digit++)
	{
		const u32 shift = 32 + digit * 8;
		u32 *places = counts[digit];
		if (places[(keys[0] >> shift) & 255] == n)
			continue;
		u32 place = 0;
		for (u32 i = 0; i < 256; i++)
			place += std::exchange(places[i], place);
		for (u32 i = 0; i < n; i++)
			spare[places[(keys[i] >> shift) & 255]++] = keys[i];
		std::swap(keys, spare);
	}
	return keys;
}

// The strips from the farthest to the nearest by their farthest point, those alike in the order they came
static void sortStrips(Storage<TranslucentStrip>& strips, const std::vector<PolyParam>& polys, const rend_context& ctx)
{
	static Storage<u64> storage;
	const u32 n = strips.size();
	storage.clear();
	u64 *keys = storage.room(n * 2);
	bool sorted = true;
	for (u32 i = 0; i < n; i++)
	{
		TranslucentStrip& s = strips[i];
		if (s.count < 3)
			s.depth = 0;
		else if (polyStates[s.poly].naomi2)
		{
			const Vertex *vtx = &ctx.verts[s.first];
			const Vertex * const end = vtx + s.count;
			glm::mat4 mvMat = glm::make_mat4(ctx.matrices[polys[s.poly].mvMatrix].mat);
			glm::vec3 min{ 1e38f, 1e38f, 1e38f };
			glm::vec3 max{ -1e38f, -1e38f, -1e38f };
			for (; vtx != end; vtx++)
			{
				glm::vec3 pos{ vtx->x, vtx->y, vtx->z };
				min = glm::min(min, pos);
				max = glm::max(max, pos);
			}
			glm::vec4 center((min + max) / 2.f, 1);
			glm::vec4 extents(max - glm::vec3(center), 0);
			// transform
			center = mvMat * center;
			glm::vec3 extentX = mvMat * glm::vec4(extents.x, 0, 0, 0);
			glm::vec3 extentY = mvMat * glm::vec4(0, extents.y, 0, 0);
			glm::vec3 extentZ = mvMat * glm::vec4(0, 0, extents.z, 0);
			// new AA extents
			glm::vec3 newExtent = glm::abs(extentX) + glm::abs(extentY) + glm::abs(extentZ);

			min = glm::vec3(center) - newExtent;
			max = glm::vec3(center) + newExtent;

			// project
			const float z = -1 / std::min(min.z, max.z);
			memcpy(&s.depth, &z, sizeof(z));
		}
		// the bits in the order of the floats, -0 with 0
		float z;
		memcpy(&z, &s.depth, sizeof(z));
		z += 0.f;
		u32 key;
		memcpy(&key, &z, sizeof(z));
		key ^= (u32)((s32)key >> 31) | 0x80000000;
		keys[i] = (u64)key << 32 | i;
		sorted = sorted && (i == 0 || keys[i - 1] < keys[i]);
	}
	if (sorted)
		return;
	keys = sortKeys(keys, keys + n, n);
	for (u32 i = 0; i < n; i++)
		order[i] = (u32)keys[i];
}

// Deadcast (markSolid): does the GPU cull triangle i of a strip
static inline bool isCulled(const Vertex *t, u32 cullMode, u32 i)
{
	if (cullMode < 2)
		return false;
	const float area = (t[1].x - t[0].x) * (t[2].y - t[0].y) - (t[2].x - t[0].x) * (t[1].y - t[0].y);
	return ((area < 0) != (bool)(i & 1)) == (cullMode == 2);
}

// The depth (1/w) plane of a triangle: x, y, constant. False for no area. Double: near-camera vertices can be a million
// pixels off screen.
static inline bool depthPlane(const Vertex *t, double plane[3])
{
	const double x1 = (double)t[1].x - t[0].x, y1 = (double)t[1].y - t[0].y, z1 = (double)t[1].z - t[0].z;
	const double x2 = (double)t[2].x - t[0].x, y2 = (double)t[2].y - t[0].y, z2 = (double)t[2].z - t[0].z;
	const double area = x1 * y2 - x2 * y1;
	if (fabs(area) < 1e-6)
		return false;
	const double inv = 1.0 / area;
	plane[0] = (z1 * y2 - z2 * y1) * inv;
	plane[1] = (x1 * z2 - x2 * z1) * inv;
	plane[2] = t[0].z - plane[0] * t[0].x - plane[1] * t[0].y;
	return true;
}

// Is triangle t outside one of s's edges, or within a quarter pixel of it (neighbours share an edge)
static inline bool isApart(const Vertex *s, const Vertex *t)
{
	const float side = (s[1].x - s[0].x) * (s[2].y - s[0].y) - (s[2].x - s[0].x) * (s[1].y - s[0].y) < 0 ? -1.f : 1.f;
	for (int i = 0; i < 3; i++)
	{
		const Vertex& a = s[i];
		const Vertex& b = s[i == 2 ? 0 : i + 1];
		const float x = (b.x - a.x) * side, y = (b.y - a.y) * side;
		const float d0 = x * (t[0].y - a.y) - y * (t[0].x - a.x);
		const float d1 = x * (t[1].y - a.y) - y * (t[1].x - a.x);
		const float d2 = x * (t[2].y - a.y) - y * (t[2].x - a.x);
		if (std::max(std::max(d0, d1), d2) <= 0.25f * (fabsf(x) + fabsf(y)))
			return true;
	}
	return false;
}

// Is a plane (x, y, constant) over 0 somewhere in the overlap of s, t and a box: t clipped by the box, then by s
static bool isPositiveInBoth(const Vertex *s, const Vertex *t, const double plane[3], float x0, float y0, float x1, float y1)
{
	struct Point { float x, y; } points[2][12] = { { { t[0].x, t[0].y }, { t[1].x, t[1].y }, { t[2].x, t[2].y } } };
	int count = 3, current = 0;
	// the box: inside where x - x0, x1 - x, y - y0 and y1 - y are not negative
	const float sides[4][3] = { { 1.f, 0.f, -x0 }, { -1.f, 0.f, x1 }, { 0.f, 1.f, -y0 }, { 0.f, -1.f, y1 } };
	for (int i = 0; i < 4 && count > 0; i++, current ^= 1)
	{
		const Point *in = points[current];
		Point *out = points[current ^ 1];
		int kept = 0;
		for (int j = 0; j < count; j++)
		{
			const Point& p = in[j];
			const Point& q = in[j + 1 == count ? 0 : j + 1];
			const float dp = sides[i][0] * p.x + sides[i][1] * p.y + sides[i][2];
			const float dq = sides[i][0] * q.x + sides[i][1] * q.y + sides[i][2];
			if (dp >= 0)
				out[kept++] = p;
			if ((dp >= 0) != (dq >= 0))
			{
				const float f = dp / (dp - dq);
				out[kept++] = { p.x + (q.x - p.x) * f, p.y + (q.y - p.y) * f };
			}
		}
		count = kept;
	}
	const float side = (s[1].x - s[0].x) * (s[2].y - s[0].y) - (s[2].x - s[0].x) * (s[1].y - s[0].y) < 0 ? -1.f : 1.f;
	for (int i = 0; i < 3 && count > 0; i++, current ^= 1)
	{
		const Vertex& a = s[i];
		const Vertex& b = s[i == 2 ? 0 : i + 1];
		const float x = (b.x - a.x) * side, y = (b.y - a.y) * side;
		const Point *in = points[current];
		Point *out = points[current ^ 1];
		int kept = 0;
		for (int j = 0; j < count; j++)
		{
			const Point& p = in[j];
			const Point& q = in[j + 1 == count ? 0 : j + 1];
			const float dp = x * (p.y - a.y) - y * (p.x - a.x);
			const float dq = x * (q.y - a.y) - y * (q.x - a.x);
			if (dp >= 0)
				out[kept++] = p;
			if ((dp >= 0) != (dq >= 0))
			{
				const float f = dp / (dp - dq);
				out[kept++] = { p.x + (q.x - p.x) * f, p.y + (q.y - p.y) * f };
			}
		}
		count = kept;
	}
	for (int j = 0; j < count; j++)
		if (plane[0] * points[current][j].x + plane[1] * points[current][j].y + plane[2] > 0)
			return true;
	return false;
}

// The lanes x, y and z are all set
static inline bool inAll(uint32x4_t lanes) {
	return (~vget_lane_u64(vreinterpret_u64_u16(vmovn_u32(lanes)), 0) & 0xffffffffffffull) == 0;
}

// Does strip b have a point behind strip a where both are drawn. low, high: their boxes and the screen intersected (x, y),
// and as low z b's farthest depth
static bool reachesBehind(const Vertex *a, u32 countA, u32 cullA, const Vertex *b, u32 countB, u32 cullB, float32x4_t low, float32x4_t high)
{
	const auto load = [](const Vertex& vtx) { return vld1q_f32(&vtx.x); };
	constexpr float None = -std::numeric_limits<float>::infinity(), Any = std::numeric_limits<float>::infinity();
	static constexpr float Wider[4] = { 0.5f, 0.5f, None, None };
	const float32x4_t wider = vld1q_f32(Wider);
	float32x4_t s1 = load(a[0]), s2 = load(a[1]);
	float32x4_t lowS = vminq_f32(s1, s2), highS = vmaxq_f32(s1, s2);	// the last edge
	for (u32 i = 0; i + 2 < countA; i++)
	{
		const Vertex *s = &a[i];
		s1 = s2;
		s2 = load(s[2]);
		const float32x4_t lowest = vminq_f32(lowS, s2), highest = vmaxq_f32(highS, s2);
		lowS = vminq_f32(s1, s2);
		highS = vmaxq_f32(s1, s2);
		const float32x4_t low0 = vmaxq_f32(lowest, low), high0 = vminq_f32(highest, high);
		// (z: b gets behind the nearest of this triangle)
		if (!inAll(vandq_u32(vcgtq_f32(vsubq_f32(high0, low0), wider), vcgtq_f32(highest, low))))
			continue;
		if (isCulled(s, cullA, i))
			continue;
		const float sz1 = vgetq_lane_f32(highest, 2);
		const float margin = sz1 * 2e-5f;	// the same surface: not behind
		const float32x4_t farther = vsetq_lane_f32(sz1 - margin, vdupq_n_f32(Any), 2);
		double planeS[3];
		bool planar = false;
		float32x4_t t1 = load(b[0]), t2 = load(b[1]);
		float32x4_t lowT = vminq_f32(t1, t2), highT = vmaxq_f32(t1, t2);
		for (u32 j = 0; j + 2 < countB; j++)
		{
			const Vertex *t = &b[j];
			t1 = t2;
			t2 = load(t[2]);
			const float32x4_t lowest = vminq_f32(lowT, t2), highest = vmaxq_f32(highT, t2);
			lowT = vminq_f32(t1, t2);
			highT = vmaxq_f32(t1, t2);
			const float32x4_t low1 = vmaxq_f32(low0, lowest), high1 = vminq_f32(high0, highest);
			if (!inAll(vandq_u32(vcgtq_f32(vsubq_f32(high1, low1), wider), vcltq_f32(lowest, farther))))
				continue;
			if (!planar)
			{
				if (!depthPlane(s, planeS))
					break;
				planar = true;
			}
			double planeT[3];
			if (isCulled(t, cullB, j) || !depthPlane(t, planeT))
				continue;
			const float x0 = vgetq_lane_f32(low1, 0), y0 = vgetq_lane_f32(low1, 1);
			const float x1 = vgetq_lane_f32(high1, 0), y1 = vgetq_lane_f32(high1, 1);
			// how far behind s it gets where their boxes meet, at most, then where they do
			const double gap[3] = { planeS[0] - planeT[0], planeS[1] - planeT[1], planeS[2] - planeT[2] - margin };
			if (gap[2] + std::max(gap[0] * x0, gap[0] * x1) + std::max(gap[1] * y0, gap[1] * y1) > 0
					&& !isApart(s, t) && !isApart(t, s) && isPositiveInBoth(s, t, gap, x0, y0, x1, y1))
				return true;
		}
	}
	return false;
}

// Deadcast: the PowerVR sorts translucent polygons per pixel, so a solid pixel hides what is behind it. Sorted by strip,
// a later strip can still reach behind an earlier one. Such an earlier strip writes its solid pixels' depth so the
// depth test drops what they hide: as it is drawn if all its pixels are solid, else in a pass before the list
// (Drawer::DrawSolidDepth). Other pixels still blend in strip order.
static void markSolid(Storage<TranslucentStrip>& strips, const rend_context& ctx)
{
	// the strips' boxes, in the order they are drawn in. later: the farthest point of a strip and all after it
	static Storage<float> storage;
	const u32 n = order.size();
	const u32 stride = n + 4;	// (read four at a time)
	storage.clear();
	float * const boxX0 = storage.room(stride * 6);
	float * const boxY0 = boxX0 + stride, * const boxZ0 = boxY0 + stride;
	float * const boxX1 = boxZ0 + stride, * const boxY1 = boxX1 + stride, * const later = boxY1 + stride;
	for (u32 k = n; k < stride; k++)
	{
		boxX0[k] = boxY0[k] = boxZ0[k] = later[k] = 1e38f;
		boxX1[k] = boxY1[k] = -1e38f;
	}
	for (u32 k = n; k-- != 0; )
	{
		const TranslucentStrip& s = strips[order[k]];
		if (s.count >= 3 && !polyStates[s.poly].naomi2)
		{
			boxX0[k] = s.x0;
			boxY0[k] = s.y0;
			boxZ0[k] = s.z0;
			boxX1[k] = s.x1;
			boxY1[k] = s.y1;
		}
		else
		{
			// draws nothing, or is not looked at
			boxX0[k] = boxY0[k] = boxZ0[k] = 1e38f;
			boxX1[k] = boxY1[k] = -1e38f;
		}
		later[k] = std::min(later[k + 1], boxZ0[k]);
	}
	// the screen (a widescreen picture goes past its sides)
	const float screenX0 = config::Widescreen ? -1e38f : 0.f;
	const float screenX1 = config::Widescreen ? 1e38f : (float)ctx.globClip.x;
	const float screenY1 = (float)ctx.globClip.y;
	const float32x4_t half = vdupq_n_f32(0.5f);
	for (u32 k = 0; k < n; k++)
	{
		TranslucentStrip& s = strips[order[k]];
		const PolyState& state = polyStates[s.poly];
		s.solidDepth = false;
		if (boxX0[k] > boxX1[k])
		{
			s.allSolid = !state.naomi2;	// draws nothing: no say in the strip it is merged with
			continue;
		}
		s.allSolid = false;
		if (!(state.solid & CanBeSolid) || ((state.solid & CanBeSolidByAlpha) && s.alpha1 < SolidAlpha))
			continue;
		s.allSolid = (state.solid & AllSolid) && (!(state.solid & AllSolidByAlpha) || s.alpha0 >= SolidAlpha);
		// its part of the screen
		const float x0 = std::max(s.x0, screenX0), x1 = std::min(s.x1, screenX1);
		const float y0 = std::max(s.y0, 0.f), y1 = std::min(s.y1, screenY1);
		if (x1 - x0 <= 0.5f || y1 - y0 <= 0.5f)
			continue;
		const float32x4_t onX0 = vdupq_n_f32(x0), onX1 = vdupq_n_f32(x1), onY0 = vdupq_n_f32(y0), onY1 = vdupq_n_f32(y1);
		const float32x4_t nearest = vdupq_n_f32(s.z1);
		for (u32 j = k + 1; later[j] < s.z1; j += 4)
		{
			// those that meet it on the screen, and get behind its nearest point
			const float32x4_t meetX0 = vmaxq_f32(onX0, vld1q_f32(boxX0 + j)), meetX1 = vminq_f32(onX1, vld1q_f32(boxX1 + j));
			const float32x4_t meetY0 = vmaxq_f32(onY0, vld1q_f32(boxY0 + j)), meetY1 = vminq_f32(onY1, vld1q_f32(boxY1 + j));
			const uint32x4_t meets = vandq_u32(vandq_u32(vcgtq_f32(vsubq_f32(meetX1, meetX0), half), vcgtq_f32(vsubq_f32(meetY1, meetY0), half)),
					vcltq_f32(vld1q_f32(boxZ0 + j), nearest));
			for (u64 left = vget_lane_u64(vreinterpret_u64_u16(vmovn_u32(meets)), 0); left != 0; )
			{
				const u32 lane = __builtin_ctzll(left) >> 4;
				left &= ~(0xffffull << (lane * 16));
				const TranslucentStrip& t = strips[order[j + lane]];
				// a vertex at infinity: assume it does
				if (s.unbounded || t.unbounded)
					s.solidDepth = true;
				else
				{
					const float32x4_t low { std::max(x0, t.x0), std::max(y0, t.y0), t.z0, 0.f };
					const float32x4_t high { std::min(x1, t.x1), std::min(y1, t.y1), 1e38f, 0.f };
					s.solidDepth = reachesBehind(&ctx.verts[s.first], s.count, state.key & 3,
							&ctx.verts[t.first], t.count, polyStates[t.poly].key & 3, low, high);
				}
				if (s.solidDepth)
					break;
			}
			if (s.solidDepth)
				break;
		}
	}
}

void getRegionTileAddrAndSize(u32& address, u32& size)
{
	address = REGION_BASE;
	const bool type1_tile = ((FPU_PARAM_CFG >> 21) & 1) == 0;
	size = (type1_tile ? 5 : 6) * 4;
	bool empty_first_region = true;
	for (int i = type1_tile ? 4 : 5; i > 0; i--)
		if ((pvr_read32p<u32>(address + i * 4) & 0x80000000) == 0)
		{
			empty_first_region = false;
			break;
		}
	if (empty_first_region)
		address += size;
	RegionArrayTile tile;
	tile.full = pvr_read32p<u32>(address);
	if (tile.PreSort)
		// Windows CE weirdness
		size = 6 * 4;
}

int getTAContextAddresses(u32 *addresses)
{
	u32 addr;
	u32 tile_size;
	getRegionTileAddrAndSize(addr, tile_size);

	RegionArrayTile tile;
	tile.full = pvr_read32p<u32>(addr);
	u32 x = tile.X;
	u32 y = tile.Y;
	u32 count = 0;
	do {
		tile.full = pvr_read32p<u32>(addr);
		if (tile.X != x || tile.Y != y)
			break;
		// Try the opaque pointer
		u32 opbAddr = pvr_read32p<u32>(addr + 4);
		if (opbAddr & 0x80000000)
		{
			// Try the translucent pointer
			opbAddr = pvr_read32p<u32>(addr + 12);
			if (opbAddr & 0x80000000)
			{
				// Try the punch-through pointer
				if (tile_size >= 24)
					opbAddr = pvr_read32p<u32>(addr + 20);
				if (opbAddr & 0x80000000)
				{
					INFO_LOG(PVR, "Can't find any non-null OPB for pass %d", count);
					break;
				}
			}
		}
		addresses[count++] = pvr_read32p<u32>(opbAddr);
		addr += tile_size;
	} while (!tile.LastRegion && count < MAX_PASSES);

	return count;
}

void fix_texture_bleeding(const PolyParam& poly, u32 first, u32 count, rend_context& ctx)
{
	if (!poly.pcw.Texture || count < 3 || poly.isNaomi2())
		return;
	// Find polygons that are facing the camera (constant z)
	// and only use 0 and 1 for U and V (some tolerance around 1 for SA2)
	// then apply a half-pixel correction on U and V.
	const u32 last = first + count;
	float z = 0.f;
	for (u32 idx = first; idx < last; idx++)
	{
		const Vertex& vtx = ctx.verts[idx];

		if (vtx.u != 0.f && (vtx.u <= 0.995f || vtx.u > 1.f))
			return;
		if (vtx.v != 0.f && (vtx.v <= 0.995f || vtx.v > 1.f))
			return;
		if (idx == first)
			z = vtx.z;
		else if (z != vtx.z)
			return;
	}
	u32 tex_width = 8 << poly.tsp.TexU;
	u32 tex_height = 8 << poly.tsp.TexV;
	for (u32 idx = first; idx < last; idx++)
	{
		Vertex& vtx = ctx.verts[idx];
		if (vtx.u > 0.995f)
			vtx.u = 1.f;
		vtx.u = (0.5f + vtx.u * (tex_width - 1)) / tex_width;
		if (vtx.v > 0.995f)
			vtx.v = 1.f;
		vtx.v = (0.5f + vtx.v * (tex_height - 1)) / tex_height;
	}
}

void fix_texture_bleeding(const std::vector<PolyParam>& polys, int first, int end, rend_context& ctx)
{
	for (int i = first; i < end; i++)
		fix_texture_bleeding(polys[i], polys[i].first, polys[i].count, ctx);
}

//
// Translucent regroup: a strip moves back to join an earlier group drawn the same way when it shares no pixel with any
// strip it passes, and each group is drawn as one polygon. Every pixel still gets its polygons in their order, and each polygon is drawn from the same
// vertices in the same order, so the picture is the same:
// - What a polygon covers is bounded by the screen box of its vertices (the vertex shader keeps w at 1 without native
//   depth interpolation, and a pixel is drawn when its centre is inside a triangle); boxes count as apart only with a
//   pixel between them.
// - A culled strip is merged with one of the other cull direction by turning it around (a repeated vertex), which moves the
//   edge ties between its own triangles. So what moves is a run of strips that are merged anyway (a unit, its turns
//   kept); it joins only a group whose first strip has its first strip's cull mode.
// - Naomi 2 polygons, whose vertices are transformed later, are never passed.
// A group's box is the union of its polygons', so passing it is checked against all of them at once.
//
// whether an index is put down for the strip (strips::indexStrip, without the indices)
static bool pushesIndex(const TranslucentStrip& s, bool naomi2, const rend_context& ctx)
{
	if (!s.suspect || naomi2)
		return s.count != 0;
	for (u32 i = 0; i < s.count; i++)
	{
		if (!isInfinite(ctx.verts[s.first + i]))
			return true;
		while (i < s.count - 1)
		{
			if (!isInfinite(ctx.verts[s.first + i + 1]))
			{
				if (s.count - (i + 1) < 3)
					i = s.count - 1;
				break;
			}
			i++;
		}
	}
	return false;
}

// A strip's polygon, for the renderer
static void fill(PolyParam& pp, const PolyParam& poly, const TranslucentStrip& s, bool sorted)
{
	pp = poly;
	pp.first = s.first;
	pp.count = s.count;
	pp.suspect = s.suspect;
	pp.solidDepth = s.solidDepth;
	pp.allSolid = s.allSolid;
	const u32 z = sorted ? s.depth : 0;
	memcpy(&pp.zvZ, &z, sizeof(z));
}

// The strip's vertices once more, at the end of the context's. Returns the first of them
static u32 placeVertices(rend_context& ctx, const TranslucentStrip& s)
{
	const u32 first = ctx.verts.size();
	Vertex * const out = ctx.verts.room(s.count);
	std::copy_n(&ctx.verts[s.first], s.count, out);
	ctx.verts.setEnd(out + s.count);
	if (!ctx.normals.empty())
	{
		// Naomi 2: a normal for each vertex
		ctx.normals.resize(ctx.verts.size());
		std::copy_n(&ctx.normals[s.first], s.count, &ctx.normals[first]);
	}
	return first;
}

// The strips grouped, each group with its index in one polygon at the end of the context's list.
// The strips of a group come from anywhere in the list, and the H700's GPU shades every vertex between the lowest and the
// highest a draw names (Drawer::hintIndexRange): their vertices are placed side by side, so that those are the group's own.
// merge: strips drawn the same way that follow each other are merged, wherever they are on the screen
static void groupStrips(rend_context& ctx, const std::vector<PolyParam>& polys, const Storage<TranslucentStrip>& strips, bool merge, bool sorted)
{
	constexpr int MaxLookBack = 64;
	constexpr u32 Spare = 4;	// read four at a time, from the last down
	constexpr u32 None = ~0u;
	const bool placing = deadcast::device::h700();
	const u32 n = order.size();
	const u32 stride = n + Spare;

	// the groups: their boxes (x1 and y1 with the pixel added that must be between two), what draws them, and their strips,
	// by the place in the order: each has the next of its group
	static Storage<float> boxes;
	static Storage<u32> links;
	boxes.clear();
	links.clear();
	float * const groupX0 = boxes.room(stride * 4) + Spare;
	float * const groupY0 = groupX0 + stride, * const groupX1 = groupY0 + stride, * const groupY1 = groupX1 + stride;
	u32 * const groupKey = links.room(stride * 4) + Spare;
	u32 * const groupFirst = groupKey + stride, * const groupLast = groupFirst + stride, * const next = groupLast + stride - Spare;
	const float32x4_t margin = vdupq_n_f32(1.f);
	int groups = 0;
	int barrier = 0;		// the group after the last that none passes
	bool moved = false;
	for (u32 k = 0; k < n; )
	{
		// a unit: strips merged anyway
		const TranslucentStrip& head = strips[order[k]];
		const PolyState& state = polyStates[head.poly];
		float32x4_t low = vld1q_f32(&head.x0), high = vld1q_f32(&head.x1);
		u32 end = k + 1;
		next[k] = None;
		if (merge && end < n && (polyStates[strips[order[end]].poly].key ^ state.key) < 4 && pushesIndex(head, state.naomi2, ctx))
			do {
				const TranslucentStrip& s = strips[order[end]];
				low = vminq_f32(low, vld1q_f32(&s.x0));
				high = vmaxq_f32(high, vld1q_f32(&s.x1));
				next[end - 1] = end;
				next[end] = None;
				end++;
			} while (end < n && (polyStates[strips[order[end]].poly].key ^ state.key) < 4);
		high = vaddq_f32(high, margin);

		int target = -1;
		if (!state.naomi2)
		{
			// the nearest group before it that is drawn the same way, if it meets none on the way there
			const u32 mask = (state.key & 3) < 2 ? ~3u : ~0u;
			const uint32x4_t masks = vdupq_n_u32(mask), key = vdupq_n_u32(state.key & mask);
			const int stop = std::max(groups - MaxLookBack, barrier);
			for (int g = groups - 4; g + 3 >= stop; g -= 4)
			{
				const uint32x4_t same = vceqq_u32(vandq_u32(vld1q_u32(groupKey + g), masks), key);
				const uint32x4_t meetsX = vandq_u32(vcleq_f32(vld1q_f32(groupX0 + g), vdupq_laneq_f32(high, 0)),
						vcgeq_f32(vld1q_f32(groupX1 + g), vdupq_laneq_f32(low, 0)));
				const uint32x4_t meetsY = vandq_u32(vcleq_f32(vld1q_f32(groupY0 + g), vdupq_laneq_f32(high, 1)),
						vcgeq_f32(vld1q_f32(groupY1 + g), vdupq_laneq_f32(low, 1)));
				const uint32x4_t either = vorrq_u32(same, vandq_u32(meetsX, meetsY));
				const u64 lanes = vget_lane_u64(vreinterpret_u64_u16(vmovn_u32(either)), 0);
				if (lanes == 0)
					continue;
				const int at = g + 3 - (__builtin_clzll(lanes) >> 4);
				if (at >= stop && (groupKey[at] & mask) == (state.key & mask))
					target = at;
				break;
			}
		}
		if (target == -1)
		{
			target = groups++;
			groupKey[target] = state.key;
			groupFirst[target] = k;
			groupX0[target] = vgetq_lane_f32(low, 0);
			groupY0[target] = vgetq_lane_f32(low, 1);
			groupX1[target] = vgetq_lane_f32(high, 0);
			groupY1[target] = vgetq_lane_f32(high, 1);
			if (state.naomi2)
				barrier = groups;
		}
		else
		{
			moved = moved || target != groups - 1;
			next[groupLast[target]] = k;
			groupX0[target] = std::min(groupX0[target], vgetq_lane_f32(low, 0));
			groupY0[target] = std::min(groupY0[target], vgetq_lane_f32(low, 1));
			groupX1[target] = std::max(groupX1[target], vgetq_lane_f32(high, 0));
			groupY1[target] = std::max(groupY1[target], vgetq_lane_f32(high, 1));
		}
		groupLast[target] = end - 1;
		k = end;
	}

	std::vector<PolyParam>& list = ctx.global_param_tr;
	const size_t before = list.size();
	PolyParam *poly = nullptr;
	// first: where the strip's vertices are
	const auto put = [&](const TranslucentStrip& s, u32 first, bool join) {
		const PolyParam& own = polys[s.poly];
		u32 * const begin = ctx.idx.room(strips::indexSize(s.count));
		u32 *out = begin;
		bool twice = false;
		if (join && poly->count != 0)
		{
			*out++ = ~0u;
			twice = own.isp.CullMode >= 2 && own.isp.CullMode != poly->isp.CullMode;
			poly->solidDepth |= s.solidDepth;
			poly->allSolid &= s.allSolid;
		}
		else
		{
			// (one without an index is not drawn, and gives way)
			if (list.size() == before || poly->count != 0)
			{
				list.emplace_back();
				poly = &list.back();
			}
			fill(*poly, own, s, sorted);
			poly->first = ctx.idx.size();
			poly->count = 0;
			poly->noVertices();
		}
		if (!s.suspect)
		{
			if (s.count != 0)
			{
				out = strips::indexWhole(out, first, s.count, twice);
				poly->lowest = std::min(poly->lowest, first);
				poly->highest = std::max(poly->highest, first + s.count - 1);
			}
		}
		else
		{
			const u32 * const strip = out;
			out = strips::indexStrip(out, ctx, first, s.count, true, own.isp.CullMode, twice);
			poly->addVertices(strip, out);
		}
		poly->count += out - begin;
		ctx.idx.setEnd(out);
	};
	if (!merge && !moved)
		for (u32 k = 0; k < n; k++)
			put(strips[order[k]], strips[order[k]].first, false);
	else
		for (int g = 0; g < groups; g++)
		{
			const bool placed = placing && next[groupFirst[g]] != None;
			for (u32 k = groupFirst[g]; k != None; k = next[k])
			{
				const TranslucentStrip& s = strips[order[k]];
				put(s, placed ? placeVertices(ctx, s) : s.first, k != groupFirst[g]);
			}
		}
	if (list.size() != before && poly->count == 0)
		list.pop_back();
}

//
// Create the vertex index, eliminating invalid vertices and merging strips when possible.
// Use primitive restart when merging strips.
//
// Returns the polygons' new end: those merged into another are taken out, if none come after them.
//
int makePrimRestartIndex(std::vector<PolyParam>& polys, int first, int end, bool merge, rend_context& ctx)
{
	if (first >= (int)polys.size())
		return end;
	PolyParam *last_poly = nullptr;
	const PolyParam *end_poly = polys.data() + end;
	for (PolyParam *poly = &polys[first]; poly != end_poly; poly++)
	{
		u32 * const begin = ctx.idx.room(strips::indexSize(poly->count));
		u32 *out = begin;
		bool dupe_next_vtx = false;
		if (last_poly != nullptr
				&& last_poly->count != 0
				&& merge && poly->equivalentIgnoreCullingDirection(*last_poly))
		{
			*out++ = ~0u;
			dupe_next_vtx = poly->isp.CullMode >= 2 && poly->isp.CullMode != last_poly->isp.CullMode;
			last_poly->solidDepth |= poly->solidDepth;
			last_poly->allSolid &= poly->allSolid;
		}
		else
		{
			last_poly = poly;
			poly->noVertices();
		}
		const u32 * const strip = out;
		out = strips::indexStrip(out, ctx, poly->first, poly->count, poly->suspect && !poly->isNaomi2(), poly->isp.CullMode, dupe_next_vtx);
		last_poly->addVertices(strip, out);
		if (last_poly == poly)
		{
			poly->first = ctx.idx.size();
			poly->count = out - begin;
		}
		else
		{
			last_poly->count += out - begin;
			poly->count = 0;
		}
		ctx.idx.setEnd(out);
	}
	if (end != (int)polys.size())
		return end;
	polys.erase(std::remove_if(polys.begin() + first, polys.end(), [](const PolyParam& pp) { return pp.count == 0; }), polys.end());
	return polys.size();
}

//
// Create the vertex index, eliminating invalid vertices and merging strips when possible.
// Use degenerate triangles to link strips.
//
void makeIndex(std::vector<PolyParam>& polys, int first, int end, bool merge, rend_context& ctx)
{
	if (first >= (int)polys.size())
		return;
	PolyParam *last_poly = nullptr;
	const PolyParam *end_poly = polys.data() + end;
	bool cullingReversed = false;
	for (PolyParam *poly = &polys[first]; poly != end_poly; poly++)
	{
		int first_index;
		bool dupe_next_vtx = false;
		if (merge
				&& last_poly != nullptr
				&& last_poly->count != 0
				&& poly->equivalentIgnoreCullingDirection(*last_poly))
		{
			const u32 last_vtx = ctx.idx[last_poly->first + last_poly->count - 1];
			ctx.idx.push_back(last_vtx);
			if (poly->isp.CullMode < 2 || poly->isp.CullMode == last_poly->isp.CullMode)
			{
				if (cullingReversed)
					ctx.idx.push_back(last_vtx);
				cullingReversed = false;
			}
			else
			{
				if (!cullingReversed)
					ctx.idx.push_back(last_vtx);
				cullingReversed = true;
			}
			dupe_next_vtx = true;
			first_index = last_poly->first;
			last_poly->solidDepth |= poly->solidDepth;
			last_poly->allSolid &= poly->allSolid;
		}
		else
		{
			last_poly = poly;
			first_index = ctx.idx.size();
			cullingReversed = false;
		}
		int last_good_vtx = -1;
		for (u32 i = 0; i < poly->count; i++)
		{
			const Vertex& vtx = ctx.verts[poly->first + i];
			if (!poly->isNaomi2() && isInfinite(vtx))
			{
				while (i < poly->count - 1)
				{
					const Vertex& next_vtx = ctx.verts[poly->first + i + 1];
					if (!isInfinite(next_vtx))
					{
						// repeat last and next vertices to link strips
						if (last_good_vtx >= 0)
						{
							verify(!dupe_next_vtx);
							ctx.idx.push_back(last_good_vtx);
							dupe_next_vtx = true;
						}
						break;
					}
					i++;
				}
			}
			else
			{
				last_good_vtx = poly->first + i;
				if (dupe_next_vtx)
				{
					ctx.idx.push_back(last_good_vtx);
					dupe_next_vtx = false;
				}
				const u32 count = ctx.idx.size() - first_index;
				if (((i ^ count) & 1) ^ cullingReversed)
					ctx.idx.push_back(last_good_vtx);
				ctx.idx.push_back(last_good_vtx);
			}
		}
		if (last_poly == poly)
		{
			poly->first = first_index;
			poly->count = ctx.idx.size() - first_index;
		}
		else
		{
			last_poly->count = ctx.idx.size() - last_poly->first;
			poly->count = 0;
		}
	}
}

// Deadcast: the translucent list of a pass, for the renderer: its strips (polys: their polygons) sorted if the pass says so,
// grouped and indexed, at the end of the context's
void buildTranslucent(rend_context& ctx, RenderPass& pass, const RenderPass& previousPass, const std::vector<PolyParam>& polys,
		Storage<TranslucentStrip>& strips, bool primRestart)
{
	const bool perPixel = config::RendererType == RenderType::OpenGL_OIT
			|| config::RendererType == RenderType::DirectX11_OIT
			|| config::RendererType == RenderType::Vulkan_OIT;
	const bool sorts = pass.autosort && !perPixel;
	const bool merge = config::PerStripSorting || perPixel;
	std::vector<PolyParam>& list = ctx.global_param_tr;
	const u32 n = strips.size();
	if (n == 0)
	{
		pass.tr_count = list.size();
		return;
	}
	describe(polys);
	order.clear();
	u32 * const numbers = order.room(n);
	for (u32 i = 0; i < n; i++)
		numbers[i] = i;
	order.setEnd(numbers + n);
	const bool sorted = sorts && config::PerStripSorting && n > 1;
	if (sorted)
	{
		sortStrips(strips, polys, ctx);
		placeLargestPlane(strips, ctx);
	}
	if (sorts && config::PerStripSorting)
		markSolid(strips, ctx);

	const bool sortsTriangles = sorts && !config::PerStripSorting;
	if (primRestart && !perPixel && !sortsTriangles && !config::NativeDepthInterpolation)
	{
		// (exact only while a polygon draws inside the screen box of its vertices, which native depth interpolation breaks)
		groupStrips(ctx, polys, strips, merge, sorted);
		pass.tr_count = list.size();
		return;
	}
	// each strip a polygon
	const int first = list.size();
	for (u32 i = 0; i < n; i++)
	{
		const TranslucentStrip& s = strips[order[i]];
		list.emplace_back();
		fill(list.back(), polys[s.poly], s, sorted);
	}
	pass.tr_count = list.size();
	if (sortsTriangles)
		sortTriangles(ctx, pass, previousPass);
	else if (primRestart)
		pass.tr_count = makePrimRestartIndex(list, first, pass.tr_count, merge, ctx);
	else
		makeIndex(list, first, pass.tr_count, merge, ctx);
}
