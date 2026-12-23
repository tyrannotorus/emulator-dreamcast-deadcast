// From Flycast, changed for Deadcast by tyrannotorus since 2026-10-30: https://github.com/tyrannotorus/emulator-dreamcast-deadcast
#pragma once
#include "types.h"
#include "ta_ctx.h"
#include "hw/sh4/sh4_if.h"

constexpr u32 SZ32 = 1;
constexpr u32 SZ64 = 2;

struct TA_context;

void ta_vtx_ListInit(bool continuation);
void ta_vtx_SoftReset();

void DYNACALL ta_vtx_data32(const SQBuffer *data);
void DYNACALL ta_vtx_handle(u32 trans);
void ta_vtx_data(const SQBuffer *data, u32 size);

// Deadcast: without fetchTextures, ta_fetch_textures() then fetches them (it may need the renderer's
// thread, which the parsing does not)
void ta_parse(TA_context *ctx, bool primRestart, bool fetchTextures = true);
void ta_fetch_textures(TA_context *ctx);

class TaTypeLut
{
public:
	static constexpr u32 INVALID_TYPE = 0xFFFFFFFF;

	static const TaTypeLut& instance() {
		static TaTypeLut _instance;
		return _instance;
	}
	u32 table[256];

private:
	TaTypeLut();
	u32 poly_data_type_id(PCW pcw);
	u32 poly_header_type_size(PCW pcw);
};
