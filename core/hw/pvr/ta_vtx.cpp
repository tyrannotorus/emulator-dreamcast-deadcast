// From Flycast, changed for Deadcast by tyrannotorus since 2026-10-30: https://github.com/tyrannotorus/emulator-dreamcast-deadcast
// Changes: Copyright 2026 tyrannotorus

/*
	TA-VTX handling

	Parsing of the TA stream and generation of vertex data !
*/
#include "ta.h"
#include "ta_ctx.h"
#include "pvr_mem.h"
#include "Renderer_if.h"
#include "ta_strips.h"
#include "cfg/option.h"

#include <algorithm>
#include <utility>

#define TACALL DYNACALL
#ifdef NDEBUG
#undef verify
#define verify(x)
#endif

static TA_context *vd_ctx;
#define vd_rc (vd_ctx->rend)

constexpr u32 ListType_None = -1;

static f32 f16(u16 v)
{
	u32 z=v<<16;
	return *(f32*)&z;
}

class BaseTAParser
{
	static Ta_Dma *DYNACALL NullVertexData(Ta_Dma *data, Ta_Dma *data_end)
	{
		INFO_LOG(PVR, "TA: Invalid state, ignoring VTX data");
		return data + SZ32;
	}

public:
	static bool startList(u32 listType)
	{
		if (CurrentList != ListType_None)
			return true;
		switch (listType)
		{
		case ListType_Opaque:
			CurrentPPlist = &vd_rc.global_param_op;
			break;
		case ListType_Punch_Through:
			CurrentPPlist = &vd_rc.global_param_pt;
			break;
		case ListType_Translucent:
			CurrentPPlist = recording ? &trPolys : &vd_rc.global_param_tr;
			break;
		case ListType_Opaque_Modifier_Volume:
		case ListType_Translucent_Modifier_Volume:
			break;
		default:
			WARN_LOG(PVR, "Invalid list type %d", listType);
			return false;
		}
		CurrentList = listType;
		CurrentPP = nullptr;
		startIndexing();

		return true;
	}

	// Before a context's data (bytes of it) is parsed. indexStrips: the strips of the opaque and punch-through lists are
	// put in the index as they end, a run of them in one PolyParam. Else each keeps its own, for makePrimRestartIndex.
	// Those of the translucent list are only noted (trStrips): buildTranslucent draws up its polygons.
	static void startPass(size_t bytes, bool first, bool indexStrips)
	{
		reserve(bytes);
		// (three for a vertex at the most: itself, a restart and one twice)
		if (indexStrips)
			vd_rc.idx.room(bytes / 32 * 3 + 64);
		trStrips.clear();
		trStrips.room(bytes / 32 + 1);
		if (recording && CurrentPPlist == &trPolys && CurrentPP != nullptr)
		{
			// the list goes on from the pass before, and its polygon with it
			const PolyParam open = *CurrentPP;
			trPolys.clear();
			trPolys.push_back(open);
			CurrentPP = &trPolys.front();
			CurrentPP->count = 0;
		}
		else
			trPolys.clear();
		trOpen = trPolys.size();
		recording = true;
		firstPass = first;
		opaqueStart = first ? 0 : vd_rc.global_param_op.size();
		punchThroughStart = vd_rc.global_param_pt.size();
		indexing = indexStrips;
		joined = false;
		startIndexing();
		// a list still open goes on after the vertices placed for the pass before (buildTranslucent)
		stripStart = vd_rc.verts.size();
		if (CurrentPP != nullptr && CurrentPP->count == 0)
			CurrentPP->first = stripStart;
	}

	// Room for the vertices of so many bytes: sprites have the most for their size, 4 in 64
	static void reserve(size_t bytes) {
		vd_rc.verts.room(bytes / 16 + strips::Slack);
		vd_rc.modtrig.room(bytes / 64 + 1);
	}

	static void endPasses() {
		indexing = indexNow = recording = recordNow = false;
	}

	// The pass has nothing in its translucent list
	static bool noTranslucent() {
		return trStrips.empty() && trPolys.size() <= trOpen;
	}

	// The background's strip, which comes before the first pass
	static void indexBackground()
	{
		PolyParam& pp = vd_rc.global_param_op.front();
		withoutBlending(pp);
		u32 *out = vd_rc.idx.room(strips::indexSize(pp.count));
		const u32 first = vd_rc.idx.size();
		u32 * const end = strips::indexStrip(out, vd_rc, pp.first, pp.count, true, pp.isp.CullMode, false);
		pp.noVertices();
		pp.addVertices(out, end);
		vd_rc.idx.setEnd(end);
		pp.first = first;
		pp.count = vd_rc.idx.size() - first;
	}

	static void endList()
	{
		if (CurrentList == ListType_None)
			return;
		if (CurrentPP != nullptr && CurrentPP->count == 0 && CurrentPP == &CurrentPPlist->back())
			CurrentPPlist->pop_back();
		CurrentPP = nullptr;
		CurrentPPlist = nullptr;

		if (CurrentList == ListType_Opaque_Modifier_Volume
				|| CurrentList == ListType_Translucent_Modifier_Volume)
			endModVol();
		CurrentList = ListType_None;
		VertexDataFP = NullVertexData;
	}

	static int getCurrentList() {
		return CurrentList;
	}

	static u32 getTileClip() {
		return tileclip_val;
	}

	static void setTileClip(u32 tileclip) {
		tileclip_val = tileclip;
	}

protected:
	static void startIndexing() {
		indexNow = indexing && (CurrentList == ListType_Opaque || CurrentList == ListType_Punch_Through);
		recordNow = recording && CurrentList == ListType_Translucent;
	}

	// The opaque polygons of the first pass are not blended
	static void withoutBlending(PolyParam& pp)
	{
		pp.tsp.DstInstr = 0;
		pp.tsp.SrcInstr = 1;
	}

	// A polygon's parameters are in: its strips follow
	static void startStrips(PolyParam& pp)
	{
		if (indexNow && firstPass && CurrentList == ListType_Opaque)
			withoutBlending(pp);
		stripStart = vd_rc.verts.size();
		suspect = false;
		joined = false;
	}

	// The vertices since the last strip are one
	static void endStrip()
	{
		const u32 count = vd_rc.verts.size() - stripStart;
		if (count == 0)
			return;
		if (indexNow)
			indexStrip(count);
		else if (recordNow)
		{
			TranslucentStrip& strip = *trStrips.room(1);
			strip.first = stripStart;
			strip.count = count;
			strip.poly = CurrentPP - trPolys.data();
			strip.suspect = suspect;
			strip.solidDepth = strip.allSolid = false;
			strips::measure(strip, vd_rc.verts.data());
			trStrips.setEnd(&strip + 1);
			CurrentPP->count += count;
		}
		else
		{
			CurrentPP->count = count;
			CurrentPP->suspect = suspect;
			nextPolyParam();
			CurrentPP->first = vd_rc.verts.size();
		}
		stripStart = vd_rc.verts.size();
		suspect = false;
	}

	static void nextPolyParam()
	{
		CurrentPPlist->push_back(*CurrentPP);
		CurrentPP = &CurrentPPlist->back();
		CurrentPP->count = 0;
	}

	// The polygon that the current one's strips are indexed in, as makePrimRestartIndex would: the last one if it is drawn
	// the same way (twice: but culled the other way around), else itself
	static PolyParam *indexHead(bool& twice)
	{
		const u32 indexed = vd_rc.idx.size();
		twice = false;
		if (CurrentPP->count != 0)
		{
			if (CurrentPP->first + CurrentPP->count == indexed)
				return CurrentPP;
			// another list came between
			nextPolyParam();
		}
		PolyParam * const pp = CurrentPP;
		PolyParam * const before = pp - 1;
		const size_t start = CurrentList == ListType_Opaque ? opaqueStart : punchThroughStart;
		if (joined || (CurrentPPlist->size() - 1 > start && before->count != 0 && before->first + before->count == indexed
				&& pp->equivalentIgnoreCullingDirection(*before)))
		{
			joined = true;
			twice = pp->isp.CullMode >= 2 && pp->isp.CullMode != before->isp.CullMode;
			return before;
		}
		pp->first = indexed;
		return pp;
	}

	// The strips that follow each other from data on, put in the index at once. Returns where it stopped: at what is no
	// vertex, or near the end of the data (endStrip and readStrip go on from there)
	template<u32 Type>
	static const u8 *indexRun(const u8 *data, const u8 *end, const strips::Faces& faces)
	{
		if ((size_t)(end - data) < 4 * strips::Formats[Type].size)
			return data;
		bool twice;
		PolyParam * const head = indexHead(twice);
		u32 * const begin = vd_rc.idx.end();
		const u32 first = stripStart;
		strips::Run run { data, vd_rc.verts.end(), begin };
		run.depth = strips::Range(vd_rc.fZ_max).depth;
		if (head->count != 0)
			*run.index++ = ~0u;
		if (twice)
		{
			*run.index++ = first;
			strips::readRun<Type, true>(run, end, first, faces);
		}
		else
			strips::readRun<Type, false>(run, end, first, faces);
		if (run.suspect)
			// strip by strip then: a vertex may have to be left out
			return data;
		u32 next = run.vertices - vd_rc.verts.data();
		if (!run.open)
			// the restart, and the first vertex of a strip that is not there
			run.index -= 1 + twice;
		else
		{
			// back to where the last strip began
			const u32 *stop = run.index;
			while (run.index != begin && run.index[-1] != ~0u)
				run.index--;
			next -= stop - run.index - twice;
			if (run.index != begin)
				run.index--;
		}
		if (run.index != begin)
		{
			if (head->count == 0)
			{
				head->noVertices();
				head->lowest = first;
			}
			head->highest = next - 1;
			head->count += run.index - begin;
			vd_rc.idx.setEnd(run.index);
		}
		strips::Range range(1.f);
		range.depth = run.depth;
		vd_rc.fZ_max = range.nearest();
		vd_rc.verts.setEnd(run.vertices);
		stripStart = next;
		return run.data;
	}

	// The same for a translucent list: its strips are noted
	template<u32 Type>
	static const u8 *recordRun(const u8 *data, const u8 *end, const strips::Faces& faces)
	{
		if ((size_t)(end - data) < strips::Formats[Type].size)
			return data;
		strips::Range range(vd_rc.fZ_max);
		Vertex *out = vd_rc.verts.end();
		TranslucentStrip *strip = trStrips.end();
		data = strips::readTranslucent<Type>(data, end, vd_rc.verts.data(), out, strip, CurrentPP - trPolys.data(), range.depth, faces);
		vd_rc.fZ_max = range.nearest();
		vd_rc.verts.setEnd(out);
		trStrips.setEnd(strip);
		const u32 next = vd_rc.verts.size();
		CurrentPP->count += next - stripStart;
		stripStart = next;
		return data;
	}

	// Puts the strip in the index
	static void indexStrip(u32 count)
	{
		bool twice;
		PolyParam * const head = indexHead(twice);
		u32 * const begin = vd_rc.idx.room(strips::indexSize(count));
		u32 *out = begin;
		if (head->count != 0)
			*out++ = ~0u;
		else
			head->noVertices();
		const u32 * const strip = out;
		out = strips::indexStrip(out, vd_rc, stripStart, count, suspect, CurrentPP->isp.CullMode, twice);
		head->addVertices(strip, out);
		vd_rc.idx.setEnd(out);
		head->count += out - begin;
		if (head->count == 0)
			// all its vertices were left out
			nextPolyParam();
	}

	typedef Ta_Dma* DYNACALL TaListFP(Ta_Dma* data, Ta_Dma* data_end);
	typedef void TACALL TaPolyParamFP(void* ptr);

	static void endModVol()
	{
		std::vector<ModifierVolumeParam> *list = nullptr;
		if (CurrentList == ListType_Opaque_Modifier_Volume)
			list = &vd_rc.global_param_mvo;
		else if (CurrentList == ListType_Translucent_Modifier_Volume)
			list = &vd_rc.global_param_mvo_tr;
		else
			return;
		if (!list->empty())
		{
			ModifierVolumeParam *p = &list->back();
			p->count = vd_rc.modtrig.size() - p->first;
			if (p->count == 0)
				list->pop_back();
		}
	}

	static void reset()
	{
		memset(FaceBaseColor, 0xff, sizeof(FaceBaseColor));
		memset(FaceOffsColor, 0xff, sizeof(FaceOffsColor));
		memset(FaceBaseColor1, 0xff, sizeof(FaceBaseColor1));
		memset(FaceOffsColor1, 0xff, sizeof(FaceOffsColor1));
		SFaceBaseColor = 0;
		SFaceOffsColor = 0;
		lmr = nullptr;
		CurrentList = ListType_None;
		CurrentPP = nullptr;
		CurrentPPlist = nullptr;
		VertexDataFP = NullVertexData;
		stripStart = 0;
		suspect = false;
		joined = false;
	}

	static const u32 *ta_type_lut;

	//cache state vars
	static u32 tileclip_val;

	//TA state vars
	static u8 FaceBaseColor[4];
	static u8 FaceOffsColor[4];
	static u8 FaceBaseColor1[4];
	static u8 FaceOffsColor1[4];
	static u32 SFaceBaseColor;
	static u32 SFaceOffsColor;
	//vdec state variables
	static ModTriangle* lmr;

	static u32 CurrentList;
	static TaListFP *VertexDataFP;

	inline static bool firstPass;
	inline static bool indexing;	// strips of the opaque and punch-through lists are indexed as they end (startPass)
	inline static bool indexNow;	// and this is such a list
	inline static size_t opaqueStart;	// the polygons from before the pass
	inline static size_t punchThroughStart;
	inline static u32 stripStart;	// the strip's first vertex
	inline static bool suspect;		// one of its vertices may have to be left out
	inline static bool joined;		// the polygon's strips go with those of the polygon before it
	inline static bool recording;	// strips of the translucent list are noted in trStrips (startPass)
	inline static bool recordNow;	// and this is that list
	inline static size_t trOpen;	// the polygons in trPolys from the pass before
	inline static const PolyParam blank = [] { PolyParam pp; pp.init(); return pp; }();
public:
	inline static std::vector<PolyParam> trPolys;	// the pass's translucent polygons
	inline static Storage<TranslucentStrip> trStrips;	// and their strips
	static std::vector<PolyParam> *CurrentPPlist;
	static PolyParam* CurrentPP;
	static TaListFP* TaCmd;
	inline static bool fetchTextures = true;
};

const u32 *BaseTAParser::ta_type_lut = TaTypeLut::instance().table;
u32 BaseTAParser::tileclip_val;
alignas(4) u8 BaseTAParser::FaceBaseColor[4];
alignas(4) u8 BaseTAParser::FaceOffsColor[4];
alignas(4) u8 BaseTAParser::FaceBaseColor1[4];
alignas(4) u8 BaseTAParser::FaceOffsColor1[4];
u32 BaseTAParser::SFaceBaseColor;
u32 BaseTAParser::SFaceOffsColor;
ModTriangle* BaseTAParser::lmr;
u32 BaseTAParser::CurrentList;
PolyParam* BaseTAParser::CurrentPP;
std::vector<PolyParam>* BaseTAParser::CurrentPPlist;
BaseTAParser::TaListFP *BaseTAParser::TaCmd;
BaseTAParser::TaListFP *BaseTAParser::VertexDataFP;

class TAParser : public BaseTAParser
{
	//Code Splitter/routers

	static Ta_Dma* TACALL ta_modvolB_32(Ta_Dma* data,Ta_Dma* data_end)
	{
		AppendModVolVertexB((TA_ModVolB*)data);
		TaCmd=ta_main;
		return data+SZ32;
	}
		
	static Ta_Dma* TACALL ta_mod_vol_data(Ta_Dma* data,Ta_Dma* data_end)
	{
		TA_VertexParam* vp=(TA_VertexParam*)data;
		if (data == data_end - SZ32)
		{
			AppendModVolVertexA(&vp->mvolA);
			//32B more needed , 32B done :)
			TaCmd=ta_modvolB_32;
			return data+SZ32;
		}
		else
		{
			//all 64B done
			// the nine coordinates follow each other
			static_assert(sizeof(ModTriangle) == 36);
			const bool kept = IsModVolList(CurrentList);
			const bool goOn = !settings.platform.isNaomi2();
			ModTriangle *out = vd_rc.modtrig.end();
			do
			{
				__builtin_prefetch((const u8 *)data + strips::ReadAhead);
				if (kept)
				{
					const u32 *in = (const u32 *)data + 1;
					u32 *words = (u32 *)out++;
					const uint32x4_t a = vld1q_u32(in), b = vld1q_u32(in + 4);
					words[8] = in[8];
					vst1q_u32(words, a);
					vst1q_u32(words + 4, b);
				}
				data += SZ64;
			} while (goOn && data_end - data >= SZ64 && data->pcw.ParaType == ParamType_Vertex_Parameter);
			vd_rc.modtrig.setEnd(out);
			return data;
		}
	}
	static Ta_Dma* TACALL ta_spriteB_data(Ta_Dma* data,Ta_Dma* data_end)
	{
		//32B more needed , 32B done :)
		TaCmd=ta_main;
			
		AppendSpriteVertexB((TA_Sprite1B*)data);

		return data+SZ32;
	}
	static Ta_Dma* TACALL ta_sprite_data(Ta_Dma* data,Ta_Dma* data_end)
	{
		verify(data->pcw.ParaType==ParamType_Vertex_Parameter);
		if (data == data_end - SZ32)
		{
			//32B more needed , 32B done :)
			TaCmd=ta_spriteB_data;

			TA_VertexParam* vp=(TA_VertexParam*)data;

			AppendSpriteVertexA(&vp->spr1A);
			return data+SZ32;
		}
		else
		{
			// those that follow each other
			const bool goOn = !settings.platform.isNaomi2();
			do
			{
				TA_VertexParam* vp=(TA_VertexParam*)data;
				strips::prefetch((const u8 *)data, SZ64 * sizeof(Ta_Dma), vd_rc.verts.end(), 4 * sizeof(Vertex));

				AppendSpriteVertexA(&vp->spr1A);
				AppendSpriteVertexB(&vp->spr1B);
				data += SZ64;
			} while (goOn && data_end - data >= SZ64 && data->pcw.ParaType == ParamType_Vertex_Parameter);

			return data;
		}
	}

	// The second 32 bytes of a 64-byte vertex whose first came at the end of the data
	template <u32 poly_type>
	static Ta_Dma* TACALL ta_poly_data_rest(Ta_Dma* data, Ta_Dma* data_end)
	{
		TaCmd = ta_main;
		// what the renderer keeps of it: the floating colours
		if constexpr (strips::Formats[poly_type].colour == strips::Colour::Float)
		{
			const f32 *colours = (const f32 *)data;
			Vertex& vtx = vd_rc.verts.back();
			(u32&)vtx.col = strips::packColour(colours);
			(u32&)vtx.spc = strips::packColour(colours + 4);
		}
		return data + SZ32;
	}

	// Strips, until something else or the end of the data
	template <u32 poly_type,u32 poly_size>
	static Ta_Dma* TACALL ta_poly_data(Ta_Dma* data, Ta_Dma* data_end)
	{
		static_assert(poly_size * sizeof(Ta_Dma) == strips::Formats[poly_type].size);
		const strips::Faces faces((u32&)FaceBaseColor, (u32&)FaceOffsColor);
		if ((indexNow || recordNow) && stripStart == vd_rc.verts.size())
		{
			const u8 *next = indexNow ? indexRun<poly_type>((const u8 *)data, (const u8 *)data_end, faces)
					: recordRun<poly_type>((const u8 *)data, (const u8 *)data_end, faces);
			data = (Ta_Dma *)next;
			// (inside a strip a whole vertex is one whatever it says)
			if (data >= data_end || (data->pcw.ParaType != ParamType_Vertex_Parameter
					&& (stripStart == vd_rc.verts.size() || data_end - data < (ptrdiff_t)poly_size)))
				return data;
		}
		// (Naomi 2 has its own commands among them: ta_main)
		const bool goOn = !settings.platform.isNaomi2();
		do
		{
			verify(data->pcw.ParaType == ParamType_Vertex_Parameter);
			Vertex *out = vd_rc.verts.end();
			strips::Range range(vd_rc.fZ_max);
			bool ended;
			if (poly_size != SZ32 && data == data_end - SZ32)
			{
				// the first half of a vertex: without its colours for now
				Ta_Dma whole[2] {};
				whole[0] = *data;
				strips::readStrip<poly_type>((const u8 *)whole, (const u8 *)(whole + 2), out, range, faces, ended);
				data += SZ32;
				TaCmd = ta_poly_data_rest<poly_type>;
			}
			else
				data = (Ta_Dma *)strips::readStrip<poly_type>((const u8 *)data, (const u8 *)data_end, out, range, faces, ended);
			vd_rc.verts.setEnd(out);
			vd_rc.fZ_max = range.nearest();
			suspect |= range.isSuspect();
			if (ended)
				endStrip();
		} while (goOn && data < data_end && data->pcw.ParaType == ParamType_Vertex_Parameter);

		return data;
	}

	static void TACALL AppendPolyParam2Full(void* vpp)
	{
		Ta_Dma* pp=(Ta_Dma*)vpp;

		AppendPolyParam2A((TA_PolyParam2A*)&pp[0]);
		AppendPolyParam2B((TA_PolyParam2B*)&pp[1]);
	}

	static void TACALL AppendPolyParam4Full(void* vpp)
	{
		Ta_Dma* pp=(Ta_Dma*)vpp;

		AppendPolyParam4A((TA_PolyParam4A*)&pp[0]);
		AppendPolyParam4B((TA_PolyParam4B*)&pp[1]);
	}
	//Second part of poly data
	template <int t>
	static Ta_Dma* TACALL ta_poly_B_32(Ta_Dma* data,Ta_Dma* data_end)
	{
		if constexpr (t == 2)
			AppendPolyParam2B((TA_PolyParam2B*)data);
		else
			AppendPolyParam4B((TA_PolyParam4B*)data);
	
		TaCmd=ta_main;
		return data+SZ32;
	}

	static Ta_Dma* TACALL ta_poly_B_Invalid(Ta_Dma* data, Ta_Dma* data_end)
	{
		WARN_LOG(PVR, "ta_poly_B_Invalid");
		TaCmd = ta_main;
		return data + SZ32;
	}

	static Ta_Dma* TACALL ta_main(Ta_Dma* data, Ta_Dma* data_end)
	{
		const bool naomi2 = settings.platform.isNaomi2();
		while (data < data_end)
		{
			if (naomi2 && (data->pcw.full & 0x08000000) != 0)
			{
				DEBUG_LOG(PVR, "Naomi 2 command detected");
				break;
			}
			switch (data->pcw.ParaType)
			{
				//Control parameter
				//32Bw3
			case ParamType_End_Of_List:
				endList();
				data += SZ32;
				break;

				//32B
			case ParamType_User_Tile_Clip:
				setClipRect(data->data_32[3] & 63, data->data_32[4] & 31, data->data_32[5] & 63, data->data_32[6] & 31);
				data += SZ32;
				break;

				//32B
			case ParamType_Object_List_Set:
				INFO_LOG(PVR, "Unsupported list type: ParamType_Object_List_Set");	// NAOMI Virtual on Oratorio Tangram
				// *cough* ignore it :p
				data += SZ32;
				break;

				//Global Parameter
				//ModVolue :32B
				//PolyType :32B/64B
			case ParamType_Polygon_or_Modifier_Volume:
				{
					setClipMode(data->pcw.User_Clip);
					//Yep , C++ IS lame & limited
					#include "ta_const_df.h"
					if (CurrentList == ListType_None && !startList(data->pcw.ListType))
					{
						// Invalid list type
						data += SZ32;
					}
					else if (IsModVolList(CurrentList))
					{
						//accept mod data
						StartModVol((TA_ModVolParam*)data);
						VertexDataFP = ta_mod_vol_data;
						data += SZ32;
					}
					else
					{
						u32 uid = ta_type_lut[data->pcw.obj_ctrl];
						if (uid == TaTypeLut::INVALID_TYPE)
						{
							WARN_LOG(PVR, "Invalid TA type %08x", data->pcw.full);
							data += SZ32;
						}
						else
						{
							u32 psz = uid >> 30;
							u32 pdid = (u8)uid;
							u32 ppid = (u8)(uid >> 8);

							VertexDataFP = ta_poly_data_lut[pdid];

							if (data <= data_end - psz)
							{
								// Full poly, 32B or 64B
								ta_poly_param_lut[ppid](data);
								data += psz;
							}
							else
							{
								// 64B, first part
								ta_poly_param_a_lut[ppid](data);
								// Handle next 32B
								TaCmd = ta_poly_param_b_lut[ppid];
								data += SZ32;
							}
						}
					}
				}
				break;
				//32B
				//Sets Sprite info , and switches to ta_sprite_data function
			case ParamType_Sprite:
				setClipMode(data->pcw.User_Clip);
				if (CurrentList != ListType_None || startList(data->pcw.ListType))
				{
					VertexDataFP = ta_sprite_data;
					AppendSpriteParam((TA_SpriteParam*)data);
				}
				data += SZ32;
				break;

				//Variable size
			case ParamType_Vertex_Parameter:
				data = VertexDataFP(data, data_end);
				break;

				//not handled
				//Assumed to be 32B
			case 3:
			case 6:
				WARN_LOG(PVR, "Unhandled param type pcw %08x", data->pcw.full);
				throw TAParserException();
				//die("Unhandled parameter");
				//data += SZ32;
				break;
			}
		}

		return data;
	}

	TAParser();

public:
	static void reset()
	{
		TaCmd = ta_main;
		BaseTAParser::reset();
		setClipRect(0, 0, 39, 14);
		setClipMode(0);
	}

private:
	static void setClipRect(u32 xmin, u32 ymin, u32 xmax, u32 ymax)
	{
		u32 rv = tileclip_val & 0xF0000000;
		rv |= xmin; 		// 6 bits
		rv |= xmax << 6;	// 6 bits
		rv |= ymin << 12;	// 5 bits
		rv |= ymax << 17;	// 5 bits
		tileclip_val = rv;
	}

	static void setClipMode(u32 mode)
	{
		//Group_En bit seems ignored, thanks p1pkin
		tileclip_val = (tileclip_val & ~0xF0000000) | (mode << 28);
	}

	//Polys  -- update code on sprites if that gets updated too --
	template<class T>
	static void glob_param_bdc_(T* pp)
	{
		PolyParam* d_pp = CurrentPP;
		if (d_pp == NULL || d_pp->count != 0)
		{
			CurrentPPlist->push_back(blank);
			d_pp = &CurrentPPlist->back();
			CurrentPP = d_pp;
		}
		else
			*d_pp = blank;
		d_pp->first = vd_rc.verts.size();

		d_pp->isp = pp->isp;
		d_pp->tsp = pp->tsp;
		d_pp->tcw = pp->tcw;
		d_pp->pcw = pp->pcw;
		d_pp->tileclip = tileclip_val;

		if (d_pp->pcw.Texture && fetchTextures)
			d_pp->texture = renderer->GetTexture(d_pp->tsp, d_pp->tcw);
		startStrips(*d_pp);
	}

	#define glob_param_bdc(pp) glob_param_bdc_( (TA_PolyParam0*)pp)

	#define poly_float_color(to,src) \
		(u32&)to = strips::packColour(&pp->src##A)

	// Poly param handling

	// Packed/Floating Color
	static void TACALL AppendPolyParam0(void* vpp)
	{
		TA_PolyParam0* pp=(TA_PolyParam0*)vpp;

		glob_param_bdc(pp);
	}

	// Intensity, no Offset Color
	static void TACALL AppendPolyParam1(void* vpp)
	{
		TA_PolyParam1* pp=(TA_PolyParam1*)vpp;

		glob_param_bdc(pp);
		poly_float_color(FaceBaseColor,FaceColor);
	}

	// Intensity, use Offset Color
	static void TACALL AppendPolyParam2A(void* vpp)
	{
		TA_PolyParam2A* pp=(TA_PolyParam2A*)vpp;

		glob_param_bdc(pp);
	}

	static void TACALL AppendPolyParam2B(void* vpp)
	{
		TA_PolyParam2B* pp=(TA_PolyParam2B*)vpp;

		poly_float_color(FaceBaseColor,FaceColor);
		poly_float_color(FaceOffsColor,FaceOffset);
	}

	// Packed Color, with Two Volumes
	static void TACALL AppendPolyParam3(void* vpp)
	{
		TA_PolyParam3* pp=(TA_PolyParam3*)vpp;

		glob_param_bdc(pp);

		CurrentPP->tsp1.full = pp->tsp1.full;
		CurrentPP->tcw1.full = pp->tcw1.full;
		if (pp->pcw.Texture && fetchTextures)
			CurrentPP->texture1 = renderer->GetTexture(pp->tsp1, pp->tcw1, 1);
	}

	// Intensity, with Two Volumes
	static void TACALL AppendPolyParam4A(void* vpp)
	{
		TA_PolyParam4A* pp=(TA_PolyParam4A*)vpp;

		glob_param_bdc(pp);

		CurrentPP->tsp1.full = pp->tsp1.full;
		CurrentPP->tcw1.full = pp->tcw1.full;
		if (pp->pcw.Texture && fetchTextures)
			CurrentPP->texture1 = renderer->GetTexture(pp->tsp1, pp->tcw1, 1);
	}

	static void TACALL AppendPolyParam4B(void* vpp)
	{
		TA_PolyParam4B* pp=(TA_PolyParam4B*)vpp;

		poly_float_color(FaceBaseColor, FaceColor0);
		poly_float_color(FaceBaseColor1, FaceColor1);
	}

	static void TACALL AppendPolyParamInvalid(void* vpp) {
		WARN_LOG(PVR, "AppendPolyParamInvalid");
	}

	static inline void update_fz(float z)
	{
		if ((s32&)vd_rc.fZ_max<(s32&)z && (s32&)z<0x49800000)
			vd_rc.fZ_max=z;
	}

	//Sprites
	static void AppendSpriteParam(TA_SpriteParam* spr)
	{
		PolyParam* d_pp = CurrentPP;
		if (CurrentPP == NULL || CurrentPP->count != 0)
		{
			if (CurrentPPlist == nullptr)	// wldkickspw
				return;
			CurrentPPlist->push_back(blank);
			d_pp = &CurrentPPlist->back();
			CurrentPP = d_pp;
		}
		else
			*d_pp = blank;
		d_pp->first = vd_rc.verts.size();
		d_pp->isp = spr->isp;
		d_pp->tsp = spr->tsp;
		d_pp->tcw = spr->tcw;
		d_pp->pcw = spr->pcw;
		d_pp->tileclip = tileclip_val;

		if (d_pp->pcw.Texture && fetchTextures)
			d_pp->texture = renderer->GetTexture(d_pp->tsp, d_pp->tcw);

		SFaceBaseColor = spr->BaseCol;
		SFaceOffsColor = spr->OffsCol;

		d_pp->isp.CullMode ^= 1;
		startStrips(*d_pp);
	}

	#define sprite_uv(indx,u_name,v_name) \
		cv[indx].u = f16(sv->u_name);\
		cv[indx].v = f16(sv->v_name);

	//Sprite Vertex Handlers
	static void AppendSpriteVertexA(TA_Sprite1A* sv)
	{
		if (CurrentPP == nullptr)
			return;

		Vertex *cv = vd_rc.verts.end();
		vd_rc.verts.setEnd(cv + 4);

		//Fill static stuff
		Vertex vtx {};
		(u32&)vtx.col = strips::unpackColour(SFaceBaseColor);
		(u32&)vtx.spc = strips::unpackColour(SFaceOffsColor);
		cv[0] = cv[1] = cv[2] = cv[3] = vtx;

		cv[2].x=sv->x0;
		cv[2].y=sv->y0;
		cv[2].z=sv->z0;
		update_fz(sv->z0);

		cv[3].x=sv->x1;
		cv[3].y=sv->y1;
		cv[3].z=sv->z1;
		update_fz(sv->z1);

		cv[1].x=sv->x2;
	}

	static void CaclulateSpritePlane(Vertex* base)
	{
		const Vertex& A=base[2];
		const Vertex& B=base[3];
		const Vertex& C=base[1];
		Vertex& P=base[0];
		//Vector AB = B-A;
		//Vector AC = C-A;
		//Vector AP = P-A;
		float AC_x=C.x-A.x,AC_y=C.y-A.y,AC_z=C.z-A.z,
			AB_x=B.x-A.x,AB_y=B.y-A.y,AB_z=B.z-A.z,
			AP_x=P.x-A.x,AP_y=P.y-A.y;

		float P_y = P.y, P_x = P.x, A_x = A.x, A_y = A.y, A_z = A.z;

		float AB_v=B.v-A.v,AB_u=B.u-A.u,
			AC_v=C.v-A.v,AC_u=C.u-A.u;

		float /*P_v,P_u,*/A_v=A.v,A_u=A.u;

		float k3 = (AC_x * AB_y - AC_y * AB_x);

		if (k3 == 0)
		{
			//throw new Exception("WTF?!");
		}

		float k2 = (AP_x * AB_y - AP_y * AB_x) / k3;

		float k1 = 0;

		if (AB_x == 0)
		{
			//if (AB_y == 0)
			//	;
			//    //throw new Exception("WTF?!");

			k1 = (P_y - A_y - k2 * AC_y) / AB_y;
		}
		else
		{
			k1 = (P_x - A_x - k2 * AC_x) / AB_x;
		}

		P.z = A_z + k1 * AB_z + k2 * AC_z;
		P.u = A_u + k1 * AB_u + k2 * AC_u;
		P.v = A_v + k1 * AB_v + k2 * AC_v;
	}

	static void AppendSpriteVertexB(TA_Sprite1B* sv)
	{
		if (CurrentPP == nullptr)
			return;
		Vertex *cv = &vd_rc.verts.back() - 3;

		cv[1].y=sv->y2;
		cv[1].z=sv->z2;
		update_fz(sv->z2);

		cv[0].x=sv->x3;
		cv[0].y=sv->y3;


		sprite_uv(2, u0,v0);
		sprite_uv(3, u1,v1);
		sprite_uv(1, u2,v2);
		//sprite_uv(0, u0,v2);//or sprite_uv(u2,v0); ?

		CaclulateSpritePlane(cv);

		update_fz(cv[0].z);

		suspect = strips::isInfinite(cv[0]) || strips::isInfinite(cv[1]) || strips::isInfinite(cv[2]) || strips::isInfinite(cv[3]);
		endStrip();
	}

	// Modifier Volumes Vertex handlers
	
	static void StartModVol(TA_ModVolParam* param)
	{
		endModVol();

		ModifierVolumeParam *p = NULL;
		if (CurrentList == ListType_Opaque_Modifier_Volume)
		{
			vd_rc.global_param_mvo.emplace_back();
			p = &vd_rc.global_param_mvo.back();
		}
		else if (CurrentList == ListType_Translucent_Modifier_Volume)
		{
			vd_rc.global_param_mvo_tr.emplace_back();
			p = &vd_rc.global_param_mvo_tr.back();
		}
		else
			return;
		p->init();
		p->isp.full = param->isp.full;
		p->isp.VolumeLast = param->pcw.Volume != 0;
		p->first = vd_rc.modtrig.size();
		p->tileclip = tileclip_val;
	}

	static void AppendModVolVertexA(TA_ModVolA* mvv)
	{
		if (CurrentList != ListType_Opaque_Modifier_Volume && CurrentList != ListType_Translucent_Modifier_Volume)
			return;
		lmr = vd_rc.modtrig.room(1);
		*lmr = {};
		vd_rc.modtrig.setEnd(lmr + 1);

		lmr->x0=mvv->x0;
		lmr->y0=mvv->y0;
		lmr->z0=mvv->z0;
		//update_fz(mvv->z0);

		lmr->x1=mvv->x1;
		lmr->y1=mvv->y1;
		lmr->z1=mvv->z1;
		//update_fz(mvv->z1);

		lmr->x2=mvv->x2;
	}

	static void AppendModVolVertexB(TA_ModVolB* mvv)
	{
		if (CurrentList != ListType_Opaque_Modifier_Volume && CurrentList != ListType_Translucent_Modifier_Volume)
			return;
		lmr->y2=mvv->y2;
		lmr->z2=mvv->z2;
		//update_fz(mvv->z2);
	}
};

static void getRegionTileClipping(u32& xmin, u32& xmax, u32& ymin, u32& ymax);
static void getRegionSettings(int passNumber, RenderPass& pass);

static bool fixesBleedingEdges() {
	return config::RenderResolution > 480 && !config::EmulateFramebuffer && config::FixUpscaleBleedingEdge;
}

// indexed: the opaque and punch-through lists are, but for that. trPolys, trStrips: the pass's translucent list
static void parseRenderPass(RenderPass& pass, const RenderPass& previousPass, rend_context& ctx, bool primRestart, bool indexed,
		const std::vector<PolyParam>& trPolys, Storage<TranslucentStrip>& trStrips)
{
	if (fixesBleedingEdges())
	{
		fix_texture_bleeding(ctx.global_param_op, previousPass.op_count, pass.op_count, ctx);
		fix_texture_bleeding(ctx.global_param_pt, previousPass.pt_count, pass.pt_count, ctx);
		for (const TranslucentStrip *strip = trStrips.data(); strip != trStrips.end(); strip++)
			fix_texture_bleeding(trPolys[strip->poly], strip->first, strip->count, ctx);
	}
	if (indexed)
		;
	else if (primRestart)
	{
		pass.op_count = makePrimRestartIndex(ctx.global_param_op, previousPass.op_count, pass.op_count, true, ctx);
		pass.pt_count = makePrimRestartIndex(ctx.global_param_pt, previousPass.pt_count, pass.pt_count, true, ctx);
	}
	else
	{
		makeIndex(ctx.global_param_op, previousPass.op_count, pass.op_count, true, ctx);
		makeIndex(ctx.global_param_pt, previousPass.pt_count, pass.pt_count, true, ctx);
	}
	pass.sorted_tr_count = previousPass.sorted_tr_count;
	buildTranslucent(ctx, pass, previousPass, trPolys, trStrips, primRestart);
}

void setTileClipping(rend_context& ctx)
{
	u32 xmax, ymax;
	getRegionTileClipping((u32&)ctx.tileClip.origin.x, xmax, (u32&)ctx.tileClip.origin.y, ymax);
	// intersect with TA global clipping
	xmax = std::min<u32>(xmax + 32, ctx.globClip.x);
	ymax = std::min<u32>(ymax + 32, ctx.globClip.y);
	ctx.tileClip.size.x = xmax - ctx.tileClip.origin.x;
	ctx.tileClip.size.y = ymax - ctx.tileClip.origin.y;
}

static void ta_parse_vdrc(TA_context* ctx, bool primRestart)
{
	verify(vd_ctx == nullptr);
	vd_ctx = ctx;

	ta_parse_reset();

	PolyParam *bgpp = &vd_rc.global_param_op.front();
	if (bgpp->pcw.Texture && BaseTAParser::fetchTextures)
		bgpp->texture = renderer->GetTexture(bgpp->tsp, bgpp->tcw);

	const bool indexStrips = primRestart && !fixesBleedingEdges();
	if (indexStrips)
		BaseTAParser::indexBackground();

	TA_context *childCtx = ctx;
	int pass = 0;
	RenderPass previousPass{};

	while (childCtx != nullptr)
	{
		Ta_Dma* ta_data = (Ta_Dma *)childCtx->getTADataBegin();
		Ta_Dma* ta_data_end = (Ta_Dma *)childCtx->getTADataEnd();
		BaseTAParser::startPass((u8 *)ta_data_end - (u8 *)ta_data, pass == 0, indexStrips);

		while (ta_data < ta_data_end)
			try {
				ta_data = BaseTAParser::TaCmd(ta_data, ta_data_end);
			} catch (const TAParserException& e) {
				break;
			}

		// Disable blending for opaque polys of the first pass
		if (pass == 0 && !indexStrips)
		{
			for (PolyParam& pp : vd_rc.global_param_op) {
				pp.tsp.DstInstr = 0;
				pp.tsp.SrcInstr = 1;
			}
		}

		bool empty_pass = vd_rc.global_param_op.size() == (pass == 0 ? 0u : (int)vd_rc.render_passes.back().op_count)
				&& vd_rc.global_param_pt.size() == (pass == 0 ? 0u : (int)vd_rc.render_passes.back().pt_count)
				&& BaseTAParser::noTranslucent();

		if (pass == 0 || !empty_pass)
		{
			vd_rc.render_passes.emplace_back();
			RenderPass& render_pass = vd_rc.render_passes.back();
			getRegionSettings(pass, render_pass);
			render_pass.op_count = vd_rc.global_param_op.size();
			render_pass.pt_count = vd_rc.global_param_pt.size();
			render_pass.tr_count = vd_rc.global_param_tr.size();
			render_pass.sorted_tr_count = 0;
			render_pass.mvo_count = vd_rc.global_param_mvo.size();
			render_pass.mvo_tr_count = vd_rc.global_param_mvo_tr.size();

			parseRenderPass(render_pass, previousPass, vd_rc, primRestart, indexStrips, BaseTAParser::trPolys, BaseTAParser::trStrips);
			previousPass = render_pass;
		}
		childCtx = childCtx->nextContext;
		pass++;
	}

	BaseTAParser::endPasses();
	vd_ctx = nullptr;
}

static void ta_parse_naomi2(TA_context* ctx, bool primRestart)
{
	for (PolyParam& pp : ctx->rend.global_param_op)
	{
		if (pp.pcw.Texture)
			pp.texture = renderer->GetTexture(pp.tsp, pp.tcw, 0);
		if (pp.tsp1.full != (u32)-1)
			pp.texture1 = renderer->GetTexture(pp.tsp1, pp.tcw1, 1);
	}
	for (PolyParam& pp : ctx->rend.global_param_pt)
	{
		if (pp.pcw.Texture)
			pp.texture = renderer->GetTexture(pp.tsp, pp.tcw, 0);
		if (pp.tsp1.full != (u32)-1)
			pp.texture1 = renderer->GetTexture(pp.tsp1, pp.tcw1, 1);
	}
	for (PolyParam& pp : ctx->rend.global_param_tr)
	{
		if (pp.pcw.Texture)
			pp.texture = renderer->GetTexture(pp.tsp, pp.tcw, 0);
		if (pp.tsp1.full != (u32)-1)
			pp.texture1 = renderer->GetTexture(pp.tsp1, pp.tcw1, 1);
	}

	ctx->rend.newRenderPass();
	RenderPass previousPass{};

	// Naomi 2's come as polygons of one strip each (ta_add_poly, or BaseTAParser::endStrip)
	std::vector<PolyParam>& translucent = ctx->rend.global_param_tr;
	const std::vector<PolyParam> all(std::move(translucent));
	translucent.clear();
	std::vector<PolyParam> polys;
	Storage<TranslucentStrip> strips;

	for (RenderPass& pass : ctx->rend.render_passes)
	{
		polys.assign(all.begin() + previousPass.tr_count, all.begin() + pass.tr_count);
		strips.clear();
		TranslucentStrip *strip = strips.room(polys.size() + 1);
		for (const PolyParam& pp : polys)
		{
			*strip = {};
			strip->first = pp.first;
			strip->count = pp.count;
			strip->poly = &pp - polys.data();
			strip->suspect = pp.suspect && !pp.isNaomi2();
			strips::measure(*strip, ctx->rend.verts.data());
			strip++;
		}
		strips.setEnd(strip);
		const u32 end = pass.tr_count;
		parseRenderPass(pass, previousPass, ctx->rend, primRestart, false, polys, strips);
		if (end != all.size())
		{
			// the counts of the passes to come go by where they were
			PolyParam none;
			none.init();
			translucent.resize(end, none);
			pass.tr_count = end;
		}
		// Disable blending for opaque polys of the first pass
		if (&pass == &ctx->rend.render_passes[0])
		{
			for (PolyParam& pp : ctx->rend.global_param_op) {
				pp.tsp.DstInstr = 0;
				pp.tsp.SrcInstr = 1;
			}
		}
		previousPass = pass;
	}
}

void ta_parse(TA_context *ctx, bool primRestart, bool fetchTextures)
{
	if (settings.platform.isNaomi2())
		ta_parse_naomi2(ctx, primRestart);
	else
	{
		BaseTAParser::fetchTextures = fetchTextures;
		try {
			ta_parse_vdrc(ctx, primRestart);
		} catch (...) {
			BaseTAParser::endPasses();
			BaseTAParser::fetchTextures = true;
			throw;
		}
		BaseTAParser::fetchTextures = true;
	}
}

// Deadcast: the textures of a context parsed without them (ta_parse), on the thread the renderer uses.
// Strips of the same polygon share theirs: a texture is looked up once for a run of them.
void ta_fetch_textures(TA_context *ctx)
{
	for (auto *params : { &ctx->rend.global_param_op, &ctx->rend.global_param_pt, &ctx->rend.global_param_tr })
	{
		const PolyParam *last = nullptr;
		for (PolyParam& pp : *params)
		{
			if (!pp.pcw.Texture)
				continue;
			if (last != nullptr && last->tsp.full == pp.tsp.full && last->tcw.full == pp.tcw.full)
				pp.texture = last->texture;
			else
				pp.texture = renderer->GetTexture(pp.tsp, pp.tcw);
			if (pp.tsp1.full != (u32)-1)
			{
				if (last != nullptr && last->tsp1.full == pp.tsp1.full && last->tcw1.full == pp.tcw1.full)
					pp.texture1 = last->texture1;
				else
					pp.texture1 = renderer->GetTexture(pp.tsp1, pp.tcw1, 1);
			}
			last = &pp;
		}
	}
}

//
// Naomi 2 stuff
//
static PolyParam *n2CurrentPP;
static ModifierVolumeParam *n2CurrentMVP;

const float identityMat[] {
	1.f, 0.f, 0.f, 0.f,
	0.f, 1.f, 0.f, 0.f,
	0.f, 0.f, 1.f, 0.f,
	0.f, 0.f, 0.f, 1.f
};

constexpr int IdentityMatIndex = 0;
constexpr int NoLightIndex = 0;

static void setDefaultMatrices()
{
	if (ta_ctx->rend.matrices.empty())
		ta_ctx->rend.matrices.push_back(*(N2Matrix *)identityMat);
}

static void setDefaultLight()
{
	if (ta_ctx->rend.lightModels.empty())
		ta_ctx->rend.lightModels.emplace_back();
}

void ta_add_poly(const PolyParam& pp)
{
	verify(ta_ctx != nullptr);
	verify(vd_ctx == nullptr);
	vd_ctx = ta_ctx;
	BaseTAParser::startList(pp.pcw.ListType);

	BaseTAParser::CurrentPPlist->push_back(pp);
	BaseTAParser::CurrentPP = nullptr; // might be invalidated
	n2CurrentPP = &BaseTAParser::CurrentPPlist->back();
	n2CurrentPP->first = ta_ctx->rend.verts.size();
	n2CurrentPP->count = 0;
	n2CurrentPP->suspect = true;
	n2CurrentPP->tileclip = BaseTAParser::getTileClip();
	setDefaultMatrices();
	if (n2CurrentPP->mvMatrix == -1)
		n2CurrentPP->mvMatrix = IdentityMatIndex;
	if (n2CurrentPP->normalMatrix == -1)
		n2CurrentPP->normalMatrix = IdentityMatIndex;
	setDefaultLight();
	if (n2CurrentPP->lightModel == -1)
		n2CurrentPP->lightModel = NoLightIndex;
	vd_ctx = nullptr;
}

void ta_add_poly(int listType, const ModifierVolumeParam& mvp)
{
	verify(ta_ctx != nullptr);
	verify(vd_ctx == nullptr);
	vd_ctx = ta_ctx;
	BaseTAParser::startList(listType);

	switch (BaseTAParser::getCurrentList())
	{
	case ListType_Opaque_Modifier_Volume:
		ta_ctx->rend.global_param_mvo.push_back(mvp);
		n2CurrentMVP = &ta_ctx->rend.global_param_mvo.back();
		break;
	case ListType_Translucent_Modifier_Volume:
		ta_ctx->rend.global_param_mvo_tr.push_back(mvp);
		n2CurrentMVP = &ta_ctx->rend.global_param_mvo_tr.back();
		break;
	default:
		die("wrong list type");
		break;
	}
	n2CurrentMVP->first = ta_ctx->rend.modtrig.size();
	n2CurrentMVP->count = 0;
	setDefaultMatrices();
	if (n2CurrentMVP->mvMatrix == -1)
		n2CurrentMVP->mvMatrix = IdentityMatIndex;
	vd_ctx = nullptr;
}

void ta_add_vertex(const N2Vertex& vtx)
{
	rend_context& rc = ta_ctx->rend;
	if (rc.normals.size() < rc.verts.size())
		rc.normals.resize(rc.verts.size());
	rc.verts.push_back(vtx);
	rc.normals.push_back({ vtx.nx, vtx.ny, vtx.nz });
	n2CurrentPP->count++;
}

void ta_add_triangle(const ModTriangle& tri)
{
	ta_ctx->rend.modtrig.push_back(tri);
	n2CurrentMVP->count++;
}

int ta_add_matrix(const float *matrix)
{
	setDefaultMatrices();
	ta_ctx->rend.matrices.push_back(*(N2Matrix *)matrix);
	return ta_ctx->rend.matrices.size() - 1;
}

int ta_add_light(const N2LightModel& light)
{
	setDefaultLight();
	ta_ctx->rend.lightModels.push_back(light);
	return ta_ctx->rend.lightModels.size() - 1;
}

u32 ta_add_ta_data(u32 *data, u32 size)
{
	verify(vd_ctx == nullptr);
	vd_ctx = ta_ctx;
	BaseTAParser::reserve(size);
	BaseTAParser::fetchTextures = false;

	Ta_Dma *ta_data = (Ta_Dma *)data;
	Ta_Dma *ta_data_end = (Ta_Dma *)(data + size / 4);
	try {
		ta_data = BaseTAParser::TaCmd(ta_data, ta_data_end);
	} catch (const FlycastException& e) {
		vd_ctx = nullptr;
		BaseTAParser::fetchTextures = true;
		throw;
	}

	vd_ctx = nullptr;
	BaseTAParser::fetchTextures = true;

	return (u8 *)ta_data - (u8 *)data;
}

u32 ta_get_tileclip() {
	return BaseTAParser::getTileClip();
}

void ta_set_tileclip(u32 tileclip) {
	BaseTAParser::setTileClip(tileclip);
}

u32 ta_get_list_type() {
	return BaseTAParser::getCurrentList();
}

void ta_set_list_type(u32 listType)
{
	verify(vd_ctx == nullptr);
	vd_ctx = ta_ctx;
	BaseTAParser::endList();
	if (listType != ListType_None)
		BaseTAParser::startList(listType);
	vd_ctx = nullptr;
}

//
// end Naomi 2
//

void ta_parse_reset()
{
	TAParser::reset();
}

//decode a vertex in the native pvr format
//used for bg poly
static void decode_pvr_vertex(u32 base, u32 ptr, Vertex* cv)
{
	//ISP
	//TSP
	//TCW
	ISP_TSP isp;
	isp.full = pvr_read32p<u32>(base);

	//XYZ
	//UV
	//Base Col
	//Offset Col

	//XYZ are _always_ there :)
	cv->x = pvr_read32p<float>(ptr);
	ptr += 4;
	cv->y = pvr_read32p<float>(ptr);
	ptr += 4;
	cv->z = pvr_read32p<float>(ptr);
	ptr += 4;

	if (isp.Texture)
	{	//Do texture , if any
		if (isp.UV_16b)
		{
			u32 uv = pvr_read32p<u32>(ptr);
			cv->u = f16((u16)uv);
			cv->v = f16((u16)(uv >> 16));
			ptr+=4;
		}
		else
		{
			cv->u = pvr_read32p<float>(ptr);
			ptr += 4;
			cv->v = pvr_read32p<float>(ptr);
			ptr += 4;
		}
	}

	//Color
	u32 col = pvr_read32p<u32>(ptr);
	ptr += 4;
	(u32&)cv->col = strips::unpackColour(col);
	if (isp.Offset)
	{
		//Intensity color (can be missing too ;p)
		u32 col = pvr_read32p<u32>(ptr);
		ptr += 4;
		(u32&)cv->spc = strips::unpackColour(col);
	}
}

void FillBGP(TA_context* ctx)
{
	// Background polygon handling
	PolyParam *bgpp = &ctx->rend.global_param_op[0];
	Vertex *cv = &ctx->rend.verts[0];

	//Get the strip base
	const u32 param_base = PARAM_BASE & 0xF00000;
	const u32 strip_base = (param_base + ISP_BACKGND_T.tag_address * 4) & VRAM_MASK;

	//Calculate the vertex size
	u32 strip_vs = 3 + ISP_BACKGND_T.skip;
	if (FPU_SHAD_SCALE.intensity_shadow == 1 && ISP_BACKGND_T.shadow == 1)
		strip_vs += ISP_BACKGND_T.skip; // 2x the size needed
	strip_vs *= 4;

	//Get vertex ptr
	const u32 strip_vert_num = ISP_BACKGND_T.tag_offset;
	u32 vertex_ptr = strip_vert_num * strip_vs + strip_base + 3 * 4;

	bgpp->isp.full = pvr_read32p<u32>(strip_base);
	bgpp->tsp.full = pvr_read32p<u32>(strip_base + 4);
	bgpp->tcw.full = pvr_read32p<u32>(strip_base + 8);
	bgpp->count = 4;
	bgpp->first = 0;
	bgpp->tileclip = 0; // disabled

	bgpp->isp.DepthMode = 7;
	bgpp->isp.CullMode = 0;// -> so that its not culled, or somehow else hidden !
	bgpp->pcw.UV_16bit = bgpp->isp.UV_16b;
	bgpp->pcw.Gouraud = bgpp->isp.Gouraud;
	bgpp->pcw.Offset = bgpp->isp.Offset;
	bgpp->pcw.Texture = bgpp->isp.Texture;
	bgpp->pcw.Shadow = ISP_BACKGND_T.shadow;

	for (int i = 0; i < 3; i++)
	{
		decode_pvr_vertex(strip_base, vertex_ptr, &cv[i]);
		vertex_ptr += strip_vs;
	}

	// Apply a negative 1e-6 bias since the background plane is clipping too much
	// (Fixes Xtreme Sports, Blue Stinger (JP) and many WinCE games using yuv FMV)
	float bg_depth = std::max(ISP_BACKGND_D.f - 1e-6f, 1e-11f);
	cv[0].z = bg_depth;
	cv[1].z = bg_depth;
	cv[2].z = bg_depth;

	float scale_x = SCALER_CTL.hscale == 1 ? 2.f : 1.f;
	if (bgpp->pcw.Texture == 0)
	{
		cv[0].x = -256.f * scale_x;
		cv[0].y = 0.f;

		cv[1].x = 896.f * scale_x;
		cv[1].y = 0.f;

		cv[2].x = cv[0].x;
		cv[2].y = 480.f;

		cv[3] = cv[2];
		cv[3].x = cv[1].x;
	}
	else
	{
		if (cv[2].x == cv[1].x) {
			cv[2].x = cv[0].x;
			cv[2].u = cv[0].u;
		}
		const float deltaU = (cv[1].u - cv[0].u) * 0.4f;
		cv[0].x -= 256.f;
		cv[0].u -= deltaU;
		cv[1].x += 256.f;
		cv[1].u += deltaU;
		cv[2].x -= 256.f;
		cv[2].u -= deltaU;

		cv[0].x *= scale_x;
		cv[1].x *= scale_x;
		cv[2].x *= scale_x;

		cv[3] = cv[2];
		cv[3].x = cv[1].x;
		cv[3].u = cv[1].u;
	}
}

static void getRegionTileClipping(u32& xmin, u32& xmax, u32& ymin, u32& ymax)
{
	xmin = 20;
	xmax = 0;
	ymin = 15;
	ymax = 0;

	u32 addr;
	u32 tile_size;
	getRegionTileAddrAndSize(addr, tile_size);

	RegionArrayTile tile;
	int maxTiles = 3000;
	do {
		tile.full = pvr_read32p<u32>(addr);
		xmin = std::min(xmin, tile.X);
		xmax = std::max(xmax, tile.X);
		ymin = std::min(ymin, tile.Y);
		ymax = std::max(ymax, tile.Y);
		addr += tile_size;
	} while (!tile.LastRegion && --maxTiles >= 0);
	if (maxTiles < 0)
		WARN_LOG(PVR, "getRegionTileClipping overflow");

	xmin *= 32;
	xmax *= 32;
	ymin *= 32;
	ymax *= 32;
}

static void getRegionSettings(int passNumber, RenderPass& pass)
{
	u32 addr;
	u32 tileSize;
	getRegionTileAddrAndSize(addr, tileSize);
	addr += passNumber * tileSize;
	RegionArrayTile tile;
	tile.full = pvr_read32p<u32>(addr);

	if (((FPU_PARAM_CFG >> 21) & 1) == 0)
		// Type 1 region header type
		pass.autosort = (ISP_FEED_CFG & 1) == 0;
	else
		// Type 2
		pass.autosort = !tile.PreSort;
	pass.z_clear = !tile.NoZClear;
	pass.mv_op_tr_shared = pvr_read32p<u32>(addr + 8) == pvr_read32p<u32>(addr + 16);
}

void rend_context::newRenderPass()
{
	RenderPass pass;
	pass.op_count = global_param_op.size();
	pass.tr_count = global_param_tr.size();
	pass.pt_count = global_param_pt.size();
	pass.mvo_count = global_param_mvo.size();
	pass.mvo_tr_count = global_param_mvo_tr.size();
	pass.sorted_tr_count = 0;
	getRegionSettings(render_passes.size(), pass);
	render_passes.push_back(pass);
}
