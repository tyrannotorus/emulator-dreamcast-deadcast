// From Flycast, changed for Deadcast by tyrannotorus since 2026-10-30: https://github.com/tyrannotorus/emulator-dreamcast-deadcast
/*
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
#include "texconv.h"
#include "cfg/option.h"
#include "hw/pvr/Renderer_if.h"
#include <arm_neon.h>
#include <algorithm>
#include <cstring>
#include <xxhash.h>

thread_local const u8 *vq_codebook;
thread_local u32 palette_index;
u32 palette16_ram[1024];
u32 palette32_ram[1024];
u32 pal_hash_256[4];
u32 pal_hash_16[64];
extern bool pal_needs_update;

u32 detwiddle[2][11][1024];
//input : address in the yyyyyxxxxx format
//output : address in the xyxyxyxy format
//U : x resolution , V : y resolution
//twiddle works on 64b words

static u32 twiddle_slow(u32 x, u32 y, u32 x_sz, u32 y_sz)
{
	u32 rv = 0; // low 2 bits are directly passed  -> needs some misc stuff to work.However
				// Pvr internally maps the 64b banks "as if" they were twiddled

	u32 sh = 0;
	x_sz >>= 1;
	y_sz >>= 1;
	while (x_sz != 0 || y_sz != 0)
	{
		if (y_sz != 0)
		{
			u32 temp = y & 1;
			rv |= temp << sh;

			y_sz >>= 1;
			y >>= 1;
			sh++;
		}
		if (x_sz != 0)
		{
			u32 temp = x & 1;
			rv |= temp << sh;

			x_sz >>= 1;
			x >>= 1;
			sh++;
		}
	}
	return rv;
}

static OnLoad _([]() {
	constexpr u32 x_sz = 1024;
	for (u32 s = 0; s < 11; s++)
	{
		u32 y_sz = 1 << s;
		for (u32 i = 0; i < x_sz; i++) {
			detwiddle[0][s][i] = twiddle_slow(i, 0, x_sz, y_sz);
			detwiddle[1][s][i] = twiddle_slow(0, i, y_sz, x_sz);
		}
	}
});

namespace
{

//
// Lines of texels made into what the GPU reads. Eight at a time.
//

// 16 bits as they are, and turned: the GPU has alpha at the bottom
struct As565
{
	static uint16x8_t convert(uint16x8_t texels) { return texels; }
};
struct As5551
{
	static uint16x8_t convert(uint16x8_t texels) { return vsriq_n_u16(vshlq_n_u16(texels, 1), texels, 15); }
};
struct As4444
{
	static uint16x8_t convert(uint16x8_t texels) { return vsriq_n_u16(vshlq_n_u16(texels, 4), texels, 12); }
};

// 32 bits, red first. A channel's top bits fill in its missing low ones.
struct Rgb565To32
{
	static uint8x8x4_t convert(uint16x8_t texels)
	{
		const uint8x8_t r = vshrn_n_u16(texels, 8);
		const uint8x8_t g = vshrn_n_u16(texels, 3);
		const uint8x8_t b = vmovn_u16(vshlq_n_u16(texels, 3));
		return { vsri_n_u8(r, r, 5), vsri_n_u8(g, g, 6), vsri_n_u8(b, b, 5), vdup_n_u8(255) };
	}
};
struct Argb1555To32
{
	static uint8x8x4_t convert(uint16x8_t texels)
	{
		const uint8x8_t r = vshrn_n_u16(texels, 7);
		const uint8x8_t g = vshrn_n_u16(texels, 2);
		const uint8x8_t b = vmovn_u16(vshlq_n_u16(texels, 3));
		const uint8x8_t a = vmovn_u16(vreinterpretq_u16_s16(vshrq_n_s16(vreinterpretq_s16_u16(texels), 15)));
		return { vsri_n_u8(r, r, 5), vsri_n_u8(g, g, 5), vsri_n_u8(b, b, 5), a };
	}
};
struct Argb4444To32
{
	static uint8x8x4_t convert(uint16x8_t texels)
	{
		const uint8x8_t r = vshrn_n_u16(texels, 4);
		const uint8x8_t g = vmovn_u16(texels);
		const uint8x8_t b = vmovn_u16(vshlq_n_u16(texels, 4));
		const uint8x8_t a = vshrn_n_u16(texels, 8);
		return { vsri_n_u8(r, r, 4), vsri_n_u8(g, g, 4), vsri_n_u8(b, b, 4), vsri_n_u8(a, a, 4) };
	}
};
// Two texels: U, Y, V, Y
struct YuvTo32
{
	// (rounded towards 0)
	template<int Bits>
	static int16x8_t divide(int16x8_t v)
	{
		const uint16x8_t sign = vreinterpretq_u16_s16(vshrq_n_s16(v, 15));
		return vshrq_n_s16(vreinterpretq_s16_u16(vsraq_n_u16(vreinterpretq_u16_s16(v), sign, 16 - Bits)), Bits);
	}
	static uint8x8x4_t convert(uint16x8_t texels)
	{
		const int16x8_t y = vreinterpretq_s16_u16(vshrq_n_u16(texels, 8));
		const int16x8_t uv = vsubq_s16(vreinterpretq_s16_u16(vandq_u16(texels, vdupq_n_u16(255))), vdupq_n_s16(128));
		const int16x8_t u = vtrn1q_s16(uv, uv);
		const int16x8_t v = vtrn2q_s16(uv, uv);
		const int16x8_t r = vaddq_s16(y, divide<3>(vmulq_n_s16(v, 11)));	// Y + (Yv-128) * (11/8) ?
		const int16x8_t g = vsubq_s16(y, divide<5>(vmlaq_n_s16(vmulq_n_s16(u, 11), v, 22)));	// Y - (Yu-128) * (11/8) * 0.25 - (Yv-128) * (11/8) * 0.5 ?
		const int16x8_t b = vaddq_s16(y, divide<6>(vmulq_n_s16(u, 110)));	// Y + (Yu-128) * (11/8) * 1.25 ?
		return { vqmovun_s16(r), vqmovun_s16(g), vqmovun_s16(b), vdup_n_u8(255) };
	}
};

// (whole eights)
template<typename Format>
void convertLine(const u16 *in, u32 *out, u32 count)
{
	for (u32 i = 0; i < count; i += 8)
		vst4_u8((u8 *)&out[i], Format::convert(vld1q_u16(&in[i])));
}

//
// Blocks of 8 x 8 texels, twiddled: a texel's place has the bits of y and x in turn, y's first.
//
constexpr u32 BlockSize = 8;

// Four lines of two 4 x 4 blocks side by side
template<typename Format>
inline void linesOf(uint16x8_t a, uint16x8_t b, uint16x8_t c, uint16x8_t d, u16 *out, size_t pitch)
{
	const auto pairs = [](uint16x8_t v) { return vreinterpretq_u32_u16(v); };
	const auto store = [](u16 *line, uint32x4_t v) { vst1q_u16(line, Format::convert(vreinterpretq_u16_u32(v))); };
	const uint32x4_t leftEven = pairs(vuzp1q_u16(a, b)), rightEven = pairs(vuzp1q_u16(c, d));
	const uint32x4_t leftOdd = pairs(vuzp2q_u16(a, b)), rightOdd = pairs(vuzp2q_u16(c, d));
	store(out, vuzp1q_u32(leftEven, rightEven));
	store(out + pitch, vuzp1q_u32(leftOdd, rightOdd));
	store(out + pitch * 2, vuzp2q_u32(leftEven, rightEven));
	store(out + pitch * 3, vuzp2q_u32(leftOdd, rightOdd));
}

// Texels of 16 bits. place: the block's first texel's
struct Texels16
{
	template<typename Format>
	static void block(const u8 *in, u32 place, u16 *out, size_t pitch)
	{
		const u16 *p = (const u16 *)in + place;
		linesOf<Format>(vld1q_u16(p), vld1q_u16(p + 8), vld1q_u16(p + 32), vld1q_u16(p + 40), out, pitch);
		linesOf<Format>(vld1q_u16(p + 16), vld1q_u16(p + 24), vld1q_u16(p + 48), vld1q_u16(p + 56), out + pitch * 4, pitch);
	}
	static u16 texel(const u8 *in, u32 place) {
		return ((const u16 *)in)[place];
	}
};

// The same by way of the codebook: an index stands for 2 x 2 of them
struct Compressed16
{
	template<typename Format>
	static void block(const u8 *in, u32 place, u16 *out, size_t pitch)
	{
		const u8 * const codebook = vq_codebook;
		in += place / 4;
		const auto entries = [codebook](u32 left, u32 right) {
			return vcombine_u16(vld1_u16((const u16 *)&codebook[left * 8]), vld1_u16((const u16 *)&codebook[right * 8]));
		};
		static constexpr u8 Lines[4] = { 0, 1, 4, 5 };
		for (u32 line : Lines)
		{
			const u8 *p = in + line;
			const uint16x8_t left = entries(p[0], p[2]);
			const uint16x8_t right = entries(p[8], p[10]);
			vst1q_u16(out, Format::convert(vuzp1q_u16(left, right)));
			vst1q_u16(out + pitch, Format::convert(vuzp2q_u16(left, right)));
			out += pitch * 2;
		}
	}
	static u16 texel(const u8 *in, u32 place) {
		return ((const u16 *)&vq_codebook[in[place / 4] * 8])[place & 3];
	}
};

// Palette indices, 8 bits each, or 4: the low half of a byte first
inline void linesOf(uint8x16_t left, uint8x16_t right, u8 *out, size_t pitch)
{
	const uint16x8_t even = vreinterpretq_u16_u8(vuzp1q_u8(left, right));
	const uint16x8_t odd = vreinterpretq_u16_u8(vuzp2q_u8(left, right));
	const uint8x16_t first = vreinterpretq_u8_u16(vuzp1q_u16(even, odd));
	const uint8x16_t second = vreinterpretq_u8_u16(vuzp2q_u16(even, odd));
	vst1_u8(out, vget_low_u8(first));
	vst1_u8(out + pitch, vget_high_u8(first));
	vst1_u8(out + pitch * 2, vget_low_u8(second));
	vst1_u8(out + pitch * 3, vget_high_u8(second));
}

template<int Bits>
struct Indices
{
	static void block(const u8 *in, u32 place, u8 *out, size_t pitch)
	{
		const u8 *p = in + place * Bits / 8;
		if constexpr (Bits == 8)
		{
			linesOf(vld1q_u8(p), vld1q_u8(p + 32), out, pitch);
			linesOf(vld1q_u8(p + 16), vld1q_u8(p + 48), out + pitch * 4, pitch);
		}
		else
		{
			const uint8x16_t left = vld1q_u8(p), right = vld1q_u8(p + 16);
			const uint8x16_t low = vdupq_n_u8(15);
			const uint8x16_t left0 = vandq_u8(left, low), left1 = vshrq_n_u8(left, 4);
			const uint8x16_t right0 = vandq_u8(right, low), right1 = vshrq_n_u8(right, 4);
			linesOf(vzip1q_u8(left0, left1), vzip1q_u8(right0, right1), out, pitch);
			linesOf(vzip2q_u8(left0, left1), vzip2q_u8(right0, right1), out + pitch * 4, pitch);
		}
	}
	static u8 texel(const u8 *in, u32 place)
	{
		if constexpr (Bits == 8)
			return in[place];
		else
			return (in[place / 2] >> ((place & 1) * 4)) & 15;
	}
};

// According to the documentation, a texture cannot be compressed and use
// a palette at the same time. However the hardware displays them
// just fine.
template<int Bits>
struct CompressedIndices
{
	static u8 texel(const u8 *in, u32 place)
	{
		constexpr u32 InEntry = 64 / Bits;
		return Indices<Bits>::texel(&vq_codebook[in[place / InEntry] * 8], place % InEntry);
	}
};

//
// Whole textures
//

// Where the texels are, for a size
struct Places
{
	const u32 *ofX;
	const u32 *ofY;

	Places(u32 width, u32 height)
		: ofX(detwiddle[0][bitscanrev(height)]), ofY(detwiddle[1][bitscanrev(width)]) {}
	u32 operator()(u32 x, u32 y) const { return ofX[x] + ofY[y]; }
};

template<typename Source, typename Format>
void twiddledTo16(PixelBuffer<u16> *pb, const u8 *in, u32 width, u32 height)
{
	const Places places(width, height);
	const size_t pitch = pb->pitch();
	u16 *out = pb->data();
	if (width < BlockSize || height < BlockSize)
	{
		// the last mipmap levels
		for (u32 y = 0; y < height; y++)
			for (u32 x = 0; x < width; x++)
				out[y * pitch + x] = vgetq_lane_u16(Format::convert(vdupq_n_u16(Source::texel(in, places(x, y)))), 0);
		return;
	}
	for (u32 y = 0; y < height; y += BlockSize, out += pitch * BlockSize)
		for (u32 x = 0; x < width; x += BlockSize)
			Source::template block<Format>(in, places(x, y), out + x, pitch);
}

constexpr u32 MaxWidth = 1024;

template<typename Source, typename Format>
void twiddledTo32(PixelBuffer<u32> *pb, const u8 *in, u32 width, u32 height)
{
	const Places places(width, height);
	const size_t pitch = pb->pitch();
	u32 *out = pb->data();
	if (width < BlockSize || height < BlockSize)
	{
		for (u32 y = 0; y < height; y++)
		{
			u16 line[BlockSize] {};
			u32 converted[BlockSize];
			for (u32 x = 0; x < width; x++)
				line[x] = Source::texel(in, places(x, y));
			convertLine<Format>(line, converted, BlockSize);
			memcpy(&out[y * pitch], converted, width * sizeof(u32));
		}
		return;
	}
	alignas(16) u16 lines[BlockSize][MaxWidth];
	for (u32 y = 0; y < height; y += BlockSize)
	{
		for (u32 x = 0; x < width; x += BlockSize)
			Source::template block<As565>(in, places(x, y), &lines[0][x], MaxWidth);
		for (u32 line = 0; line < BlockSize; line++, out += pitch)
			convertLine<Format>(lines[line], out, width);
	}
}

template<int Bits>
void twiddledTo8(PixelBuffer<u8> *pb, const u8 *in, u32 width, u32 height)
{
	const Places places(width, height);
	const size_t pitch = pb->pitch();
	u8 *out = pb->data();
	if (width < BlockSize || height < BlockSize)
	{
		for (u32 y = 0; y < height; y++)
			for (u32 x = 0; x < width; x++)
				out[y * pitch + x] = Indices<Bits>::texel(in, places(x, y));
		return;
	}
	for (u32 y = 0; y < height; y += BlockSize, out += pitch * BlockSize)
		for (u32 x = 0; x < width; x += BlockSize)
			Indices<Bits>::block(in, places(x, y), out + x, pitch);
}

template<typename Pixel>
const u32 *palette() {
	return sizeof(Pixel) == 2 ? &palette16_ram[palette_index] : &palette32_ram[palette_index];
}

template<int Bits, typename Pixel>
void paletted(PixelBuffer<Pixel> *pb, const u8 *in, u32 width, u32 height)
{
	const Places places(width, height);
	const size_t pitch = pb->pitch();
	const u32 * const colours = palette<Pixel>();
	Pixel *out = pb->data();
	if (width < BlockSize || height < BlockSize)
	{
		for (u32 y = 0; y < height; y++)
			for (u32 x = 0; x < width; x++)
				out[y * pitch + x] = colours[Indices<Bits>::texel(in, places(x, y))];
		return;
	}
	for (u32 y = 0; y < height; y += BlockSize, out += pitch * BlockSize)
		for (u32 x = 0; x < width; x += BlockSize)
		{
			u8 indices[BlockSize][BlockSize];
			Indices<Bits>::block(in, places(x, y), indices[0], BlockSize);
			Pixel *line = out + x;
			for (u32 i = 0; i < BlockSize; i++, line += pitch)
				for (u32 j = 0; j < BlockSize; j++)
					line[j] = colours[indices[i][j]];
		}
}

template<int Bits, typename Pixel>
void compressedPaletted(PixelBuffer<Pixel> *pb, const u8 *in, u32 width, u32 height)
{
	const Places places(width, height);
	const size_t pitch = pb->pitch();
	const u32 * const colours = palette<Pixel>();
	Pixel *out = pb->data();
	for (u32 y = 0; y < height; y++, out += pitch)
		for (u32 x = 0; x < width; x++)
			out[x] = colours[CompressedIndices<Bits>::texel(in, places(x, y))];
}

// Texels line by line. width: from a line to the next, in the texture's data
template<typename Format>
void planar(PixelBuffer<u32> *pb, const u8 *in, u32 width, u32 height)
{
	const size_t pitch = pb->pitch();
	const u32 count = std::min<u32>(width, pitch);
	u32 *out = pb->data();
	for (u32 y = 0; y < height; y++, in += width * 2, out += pitch)
		convertLine<Format>((const u16 *)in, out, count);
}

// An index stands for 4 of them
template<typename Format>
void compressedPlanar(PixelBuffer<u32> *pb, const u8 *in, u32 width, u32 height)
{
	const size_t pitch = pb->pitch();
	const u32 count = std::min<u32>(width, pitch);
	const u8 * const codebook = vq_codebook;
	u32 *out = pb->data();
	for (u32 y = 0; y < height; y++, in += width / 4, out += pitch)
		for (u32 x = 0; x < count; x += 8)
		{
			const u8 *p = &in[x / 4];
			const uint16x8_t texels = vcombine_u16(vld1_u16((const u16 *)&codebook[p[0] * 8]), vld1_u16((const u16 *)&codebook[p[1] * 8]));
			vst4_u8((u8 *)&out[x], Format::convert(texels));
		}
}

template<typename Format16, typename Format32>
void convertPalette(const u32 *colours)
{
	for (int i = 0; i < 1024; i += 8)
	{
		const uint16x8_t texels = vuzp1q_u16(vreinterpretq_u16_u32(vld1q_u32(&colours[i])), vreinterpretq_u16_u32(vld1q_u32(&colours[i + 4])));
		const uint16x8_t converted = Format16::convert(texels);
		vst1q_u32(&palette16_ram[i], vmovl_u16(vget_low_u16(converted)));
		vst1q_u32(&palette16_ram[i + 4], vmovl_high_u16(converted));
		vst4_u8((u8 *)&palette32_ram[i], Format32::convert(texels));
	}
}

}

void palette_update()
{
	if (!pal_needs_update)
		return;
	pal_needs_update = false;
	rend_updatePalette();

	switch (PAL_RAM_CTRL & 3)
	{
	case 0:
		convertPalette<As5551, Argb1555To32>(PALETTE_RAM);
		break;

	case 1:
		convertPalette<As565, Rgb565To32>(PALETTE_RAM);
		break;

	case 2:
		convertPalette<As4444, Argb4444To32>(PALETTE_RAM);
		break;

	case 3:
		for (int i = 0; i < 1024; i++)
			palette32_ram[i] = Unpacker8888<RGBAPacker>::unpack(PALETTE_RAM[i]);
		break;
	}
	for (std::size_t i = 0; i < std::size(pal_hash_16); i++)
		pal_hash_16[i] = XXH32(&PALETTE_RAM[i << 4], 16 * 4, 7);
	for (std::size_t i = 0; i < std::size(pal_hash_256); i++)
		pal_hash_256[i] = XXH32(&PALETTE_RAM[i << 8], 256 * 4, 7);
}

const PvrTexInfo pvrTexInfo[8] =
{
	// name, bpp, final format, then to 16 bpp: twiddled, VQ; to 32 bpp: planar, twiddled, VQ, planar VQ;
	// to 8 bpp (palette)
	{ "1555", 16, TextureType::_5551, twiddledTo16<Texels16, As5551>, twiddledTo16<Compressed16, As5551>,
		planar<Argb1555To32>, twiddledTo32<Texels16, Argb1555To32>, twiddledTo32<Compressed16, Argb1555To32>,
		compressedPlanar<Argb1555To32>, nullptr },
	{ "565", 16, TextureType::_565, twiddledTo16<Texels16, As565>, twiddledTo16<Compressed16, As565>,
		planar<Rgb565To32>, twiddledTo32<Texels16, Rgb565To32>, twiddledTo32<Compressed16, Rgb565To32>,
		compressedPlanar<Rgb565To32>, nullptr },
	{ "4444", 16, TextureType::_4444, twiddledTo16<Texels16, As4444>, twiddledTo16<Compressed16, As4444>,
		planar<Argb4444To32>, twiddledTo32<Texels16, Argb4444To32>, twiddledTo32<Compressed16, Argb4444To32>,
		compressedPlanar<Argb4444To32>, nullptr },
	{ "yuv", 16, TextureType::_8888, nullptr, nullptr,
		planar<YuvTo32>, twiddledTo32<Texels16, YuvTo32>, twiddledTo32<Compressed16, YuvTo32>,
		compressedPlanar<YuvTo32>, nullptr },
	{ "bumpmap", 16, TextureType::_4444, twiddledTo16<Texels16, As4444>, twiddledTo16<Compressed16, As4444>,
		planar<Argb4444To32>, twiddledTo32<Texels16, Argb4444To32>, twiddledTo32<Compressed16, Argb4444To32>,
		compressedPlanar<Argb4444To32>, nullptr },
	{ "pal4", 4, TextureType::_5551, paletted<4, u16>, compressedPaletted<4, u16>,
		nullptr, paletted<4, u32>, compressedPaletted<4, u32>, nullptr, twiddledTo8<4> },
	{ "pal8", 8, TextureType::_5551, paletted<8, u16>, compressedPaletted<8, u16>,
		nullptr, paletted<8, u32>, compressedPaletted<8, u32>, nullptr, twiddledTo8<8> },
	{ "ns/1555", 0 },
};
