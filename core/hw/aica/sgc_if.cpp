// From Flycast, changed for Deadcast by tyrannotorus since 2026-12-27: https://github.com/tyrannotorus/emulator-dreamcast-deadcast
// Changes: Copyright 2026 tyrannotorus
/*
	This file is part of reicast.

    reicast is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    reicast is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with reicast.  If not, see <https://www.gnu.org/licenses/>.

    Some PLFO and FEG code from Highly_Theoretical lib by Neill Corlett
    (https://gitlab.com/kode54/highly_theoretical)
 */

#include "sgc_if.h"
#include "aica.h"
#include "aica_if.h"
#include "aica_mem.h"
#include "dsp.h"
#include "audio/audiostream.h"
#include "hw/gdrom/gdrom_if.h"
#include "cfg/option.h"
#include "serialize.h"

#include <algorithm>
#include <cmath>

#undef FAR

//#define CLIP_WARN
#define key_printf(...) DEBUG_LOG(AICA, __VA_ARGS__)
#define aeg_printf(...) DEBUG_LOG(AICA, __VA_ARGS__)
#define feg_printf(...) DEBUG_LOG(AICA, __VA_ARGS__)
#define step_printf(...) DEBUG_LOG(AICA, __VA_ARGS__)

#ifdef CLIP_WARN
#define clip_verify(x) verify(x)
#else
#define clip_verify(x)
#endif

namespace aica::sgc
{
//Sound generation, mixin, and channel regs emulation
//x.15
static s32 volume_lut[16];
//255 -> mute
//Converts Send levels to TL-compatible values (DISDL, etc)
static const u32 SendLevel[16] =
{
	255, 14 << 3, 13 << 3, 12 << 3, 11 << 3, 10 << 3, 9 << 3, 8 << 3,
	7 << 3, 6 << 3, 5 << 3, 4 << 3, 3 << 3, 2 << 3, 1 << 3, 0 << 3
};
// xx.15 format. >=255 is muted. As long as a channel's attenuations can add up to: the amplitude LFO, the envelope,
// TL, a send level and the pan at 255 each.
static s32 tl_lut[5 * 256];

//in ms :)
static const double AEG_Attack_Time[64] =
{
	-1,-1,8100.0,6900.0,6000.0,4800.0,4000.0,3400.0,3000.0,2400.0,2000.0,1700.0,1500.0,
	1200.0,1000.0,860.0,760.0,600.0,500.0,430.0,380.0,300.0,250.0,220.0,190.0,150.0,130.0,110.0,95.0,
	76.0,63.0,55.0,47.0,38.0,31.0,27.0,24.0,19.0,15.0,13.0,12.0,9.4,7.9,6.8,6.0,4.7,3.8,3.4,3.0,2.4,
	2.0,1.8,1.6,1.3,1.1,0.93,0.85,0.65,0.53,0.44,0.40,0.35,0.0,0.0
};
static const double AEG_DSR_Time[64] =
{
	-1,-1,118200.0,101300.0,88600.0,70900.0,59100.0,50700.0,44300.0,35500.0,29600.0,25300.0,22200.0,17700.0,
	14800.0,12700.0,11100.0,8900.0,7400.0,6300.0,5500.0,4400.0,3700.0,3200.0,2800.0,2200.0,1800.0,1600.0,1400.0,1100.0,
	920.0,790.0,690.0,550.0,460.0,390.0,340.0,270.0,230.0,200.0,170.0,140.0,110.0,98.0,85.0,68.0,57.0,49.0,43.0,34.0,
	28.0,25.0,22.0,18.0,14.0,12.0,11.0,8.5,7.1,6.1,5.4,4.3,3.6,3.1
};

static const float PLFOS_Scale[8] = { 0.f, 3.61f, 7.22f, 14.44f, 28.88f, 57.75f, 115.5f, 231.f };
static int PLFO_Scales[8][256];

#define EG_STEP_BITS (16)
#define AEG_ATTACK_SHIFT 16

//Steps per sample
static u32 AEG_ATT_SPS[64];
static u32 AEG_DSR_SPS[64];
static u32 FEG_SPS[64];

static const char* stream_names[]=
{
	"0: 16-bit PCM (two's complement format)",
	"1: 8-bit PCM (two's complement format)",
	"2: 4-bit ADPCM (Yamaha format)",
	"3: 4-bit ADPCM long stream"
};

//x.8 format
static constexpr s32 adpcm_qs[8] =
{
	0x0e6, 0x0e6, 0x0e6, 0x0e6, 0x133, 0x199, 0x200, 0x266,
};
static const s32 qtable[32] = {
	 2048,  1536,  1024,   512,
	    0,  -256,  -512,  -768,
	-1024, -1280, -1536, -1792,
	-2048, -2176, -2304, -2432,
	-2560, -2688, -2816, -2944,
	-3072, -3136, -3200, -3264,
	-3328, -3392, -3456, -3520,
	-3584, -3648, -3712, -3776
};

static constexpr u32 RAND_FACTOR = 0x41c64e6d;
static constexpr u32 RAND_TERM = 0x3039;

//Remove the fractional part by chopping..
static SampleType FPs(SampleType a, int bits) {
	return a >> bits;
}

//Fixed point mul w/ rounding :)
template<typename T>
static T FPMul(T a, T b, int bits) {
	return (a * b) >> bits;
}

static void VolumePan(SampleType value, u32 vol, u32 pan, SampleType& outl, SampleType& outr)
{
	SampleType temp = FPMul(value, volume_lut[vol], 15);
	SampleType Sc = FPMul(temp, volume_lut[0xF - (pan & 0xF)], 15);
	if (pan & 0x10)
	{
		outl += temp;
		outr += Sc;
	}
	else
	{
		outl += Sc;
		outr += temp;
	}
}

class VmuBeep
{
public:
	void init()
	{
		active = false;
		att = 256;
		waveIdx.full = 0;
		waveStep = 0;
	}

	void update(int period, int on)
	{
		if (on == 0 || period == 0 || on >= period) {
			active = false;
		}
		else
		{
			// on (duty cycle) is ignored
			active = true;
			// 6 MHz clock
			int freq = 6000000 / 6 / period;
			waveStep = freq * 1024 / 2698;
		}
	}

	SampleType getSample()
	{
		if (!active && att >= 256)
			return 0;

		waveIdx.full += waveStep;
		waveIdx.ip %= std::size(wave);
		int nextIdx = (waveIdx.ip + 1) % std::size(wave);
		SampleType s = (FPMul(wave[waveIdx.ip], (int)(1024 - waveIdx.fp), 10) + FPMul(wave[nextIdx], (int)waveIdx.fp, 10)) * 2;

		s = FPMul(s, tl_lut[att], 15);
		if (active)
			att = std::max(att - 2, 0);
		else
			att = std::min(att + 2, 256);
		return s;
	}

	void serialize(Serializer& ser)
	{
		ser << active;
		ser << att;
		ser << waveIdx;
		ser << waveStep;
	}

	void deserialize(Deserializer& deser)
	{
		if (deser.version() < Deserializer::V49)
		{
			if (deser.version() >= Deserializer::V22)
			{
				deser.skip<int>();	// beepOn
				deser.skip<int>();	// beepPeriod
				deser.skip<int>();	// beepCounter
			}
			init();
		}
		else
		{
			deser >> active;
			deser >> att;
			deser >> waveIdx;
			deser >> waveStep;
		}
	}

private:
	bool active = false;
	int att = 256;
	fp_22_10 waveIdx {};
	int waveStep = 0;

	// 2698 Hz
	static constexpr SampleType wave[] = {   503, -3519,
		-7540, -8214, -8209, -8214, -8209, -5199, -1172,  2843,
		 6873,  8207,  8214,  8209,  8212,  5866,  1840, -2175,
		-6203, -8210, -8215, -8209, -8214, -6533, -2516,  1507,
		 5526,  8212,  8210,  8212,  8210,  7206,  3187,  -841,
		-4856, -8215, -8209, -8214, -8208, -7882, -3850,   162,
		 4187,  8213,  8208,  8213,  8209,  8211,  4525 };
};
static VmuBeep beep;

#pragma pack(push, 1)
//All regs are 16b , aligned to 32b (upper bits 0?)
struct ChannelCommonData
{
	//+00 [0]
	//SA is half at reg 0 and the rest at reg 1
	u32 SA_hi:7;
	u32 PCMS:2;
	u32 LPCTL:1;
	u32 SSCTL:1;
	u32 :3;
	u32 KYONB:1;
	u32 KYONEX:1;

	u32 :16;

	//+04 [1]
	//SA (defined above)
	u32 SA_low:16;

	u32 :16;

	//+08 [2]
	u32 LSA:16;

	u32 :16;

	//+0C [3]
	u32 LEA:16;

	u32 :16;

	//+10 [4]
	u32 AR:5;
	u32 :1;
	u32 D1R:5;
	u32 D2R:5;

	u32 :16;

	//+14 [5]
	u32 RR:5;
	u32 DL:5;
	u32 KRS:4;
	u32 LPSLNK:1;
	u32 :1;

	u32 :16;

	//+18[6]
	u32 FNS:10;
	u32 :1;
	u32 OCT:4;
	u32 :1;

	u32 :16;

	//+1C	RE	LFOF[4:0]	PLFOWS	PLFOS[2:0]	ALFOWS	ALFOS[2:0]
	u32 ALFOS:3;
	u32 ALFOWS:2;

	u32 PLFOS:3;
	u32 PLFOWS:2;

	u32 LFOF:5;
	u32 LFORE:1;

	u32 :16;

	//+20	--	IMXL[3:0]	ISEL[3:0]
	u32 ISEL:4;
	u32 IMXL:4;
	u32 :8;

	u32 :16;

	//+24	--	DISDL[3:0]	--	DIPAN[4:0]
	u32 DIPAN:5;
	u32 :3;
	
	u32 DISDL:4;
	u32 :4;

	u32 :16;
	

	//+28	TL[7:0]	--	Q[4:0]
	u32 Q:5;
	u32 LPOFF:1;		// not documented: 0: LPF enabled, 1: LPF disabled
	u32 VOFF:1;			// not documented: 0: attenuation enabled, 1: attenuation disabled (TL, AEG, ALFO)
	u32 :1;

	u32 TL:8;

	u32 :16;

	//+2C	--	FLV0[12:0]
	u32 FLV0:13;
	u32 :3;

	u32 :16;

	//+30	--	FLV1[12:0]
	u32 FLV1:13;
	u32 :3;
	
	u32 :16;

	//+34	--	FLV2[12:0]
	u32 FLV2:13;
	u32 :3;
	
	u32 :16;

	//+38	--	FLV3[12:0]
	u32 FLV3:13;
	u32 :3;
	
	u32 :16;

	//+3C	--	FLV4[12:0]
	u32 FLV4:13;
	u32 :3;
	
	u32 :16;
	
	//+40	--	FAR[4:0]	--	FD1R[4:0]
	u32 FD1R:5;
	u32 :3;
	u32 FAR:5;
	u32 :3;

	u32 :16;

	//+44	--	FD2R[4:0]	--	FRR[4:0]
	u32 FRR:5;
	u32 :3;
	u32 FD2R:5;
	u32 :3;

	u32 :16;
};
#pragma pack(pop)


enum EGState
{
	EG_Attack = 0,
	EG_Decay1 = 1,
	EG_Decay2 = 2,
	EG_Release = 3
};

enum class LFOType
{
	Sawtooth,
	Square,
	Triangle,
	Random
};

enum PCMSType
{
	PCM16 = 0,
	PCM8 = 1,
	ADPCM = 2,
	ADPCM_STREAM = 3,
	NOISE = 4,
};

/*
	KEY_OFF->KEY_ON : Resets everything, and starts playback (EG: A)
	KEY_ON->KEY_ON  : nothing
	KEY_ON->KEY_OFF : Switches to RELEASE state (does not disable channel)

*/

struct alignas(64) ChannelEx
{
	static ChannelEx Chans[64];
	static u64 playing;	// a bit for each channel that is enabled

	static constexpr u8 NotDecoded = 0xff;		// adpcm.nextNibble
	static constexpr u32 NoCoefs = ~0u;		// FEG.coefValue

	//
	// What each sample reads of a playing channel comes first, in one cache line (two with ADPCM or a filter)
	//
	fp_22_10 step;
	u32 pitch;			// what step grows by: update_rate, with the pitch LFO on it
	SampleType s0, s1;
	u32 CA;
	u32 plainEnd;		// where the end of the sound, its loop or its envelope first matters (UpdatePlainEnd)
	u32 SA;
	u32 lfoCounter;
	u16 attLeft, attRight, attDsp;
	u8 format;			// PCMSType
	u8 alfo;
	bool attenuated;	// by the envelope and the amplitude LFO
	bool filtered;
	s32 aegValue;
	u32 aegRate;		// what it grows by in its state
	u32 aegLimit;		// where the state may end (AegStep)
	SampleType *dspOut;

	struct
	{
		//used in adpcm decoding
		s32 last_quant;
		// the sample after this one is decoded already, as s1: from what, and the quantization after it
		s32 nextQuant;
		u8 nextNibble;
		bool in_loop;
		// Saved quantization and previous sample used in PCMS mode 2 (yamaha ADPCM)
		s32 loopstart_quant;
		SampleType loopstart_prev_sample;

		void Reset(ChannelEx* ch)
		{
			last_quant = 127;
			nextNibble = NotDecoded;
			loopstart_quant = 0;
			loopstart_prev_sample = 0;
			in_loop = false;

			ch->s0 = 0;
		}
	} adpcm;

	struct
	{
		u32 LSA;
		u32 LEA;
		u32 alignedLEA;

		u8 looped;
	} loop;

	struct
	{
		// for this value, until UpdateFEG
		u32 coefValue;
		s64 a0, b1, b2;

		u32 value;
		u32 GetValue() { return value >> EG_STEP_BITS;}
		void SetValue(u32 fegb) { value = fegb << EG_STEP_BITS; }

		EGState state = EG_Attack;

		SampleType prev1;
		SampleType prev2;
		s32 fractSave;
		s32 q;
		u32 AttackRate;
		u32 Decay1Rate;
		u32 Decay2Rate;
		u32 ReleaseRate;
	} FEG;

	struct
	{
		EGState state = EG_Attack;

		u32 AttackRate;
		u32 Decay1Rate;
		u32 Decay2Value;
		u32 Decay2Rate;
		u32 ReleaseRate;
	} AEG;
	s32 AegLevel() const { return aegValue >> EG_STEP_BITS; }
	void SetAegLevel(u32 level) { aegValue = level << EG_STEP_BITS; }

	struct
	{
		u32 start_value;
		u8 state;
		u8 alfo_shft;
		const int *plfo_scale;
		LFOType alfoType;
		LFOType plfoType;
	} lfo;

	ChannelCommonData* ccd;
	u32 update_rate;
	u32 noise_state;//for Noise generator
	bool enabled;	//set to false to 'freeze' the channel
	bool quiet;
	int ChannelNumber;

	void AegStep();
	void FegStep();
	void LfoStep();
	void CalcAlfo();
	void CalcPlfo();
	void Advance(u32 count);
	void DecodePlainADPCM(u32 count);
	template<PCMSType PCMS>
	void StreamStep(u32 count);
	template<PCMSType PCMS, bool Last>
	void StepDecodeSample(u32 CA);

	void Init(int cn, u8* ccd_raw)
	{
		ccd = (ChannelCommonData*)&ccd_raw[cn * 0x80];
		ChannelNumber = cn;
		lfo.plfo_scale = PLFO_Scales[0];
		quiet = true;
		for (u32 i = 0; i < 0x80; i += 2)
			RegWrite(i, 2);
		quiet = false;
		disable();
	}

	void disable()
	{
		SetEnabled(false);
		SetAegState(EG_Release);
		SetAegLevel(0x3FF);
		CA = 0;
	}

	void enable() {
		SetEnabled(true);
	}

	void SetEnabled(bool on)
	{
		enabled = on;
		const u64 bit = 1ull << ChannelNumber;
		playing = on ? playing | bit : playing & ~bit;
	}

	SampleType lowPassFilter(SampleType sample)
	{
		constexpr u32 COEF_BITS = 30;
		const u32 fv = FEG.GetValue();
		const u32 exp = fv >> 9;
		if (fv != FEG.coefValue)
		{
			const u32 mant = (fv & 0x1FF) | 0x200;
			u64 a0 = ((u64)mant << 30) >> ((15 - exp) * 2);
			a0 *= (mant - 1) / 8;
			a0 >>= (47 - COEF_BITS);
			s64 f = ((s64)mant << exp) << (COEF_BITS - 25);
			f += (s64)FEG.q * f / 4096;
			FEG.a0 = a0;
			FEG.b1 = 128ll * 1024 * (1 << (COEF_BITS - 16)) - (f + a0);
			FEG.b2 = 64ll * 1024 * (1 << (COEF_BITS - 16)) - f;
			FEG.coefValue = fv;
		}
		if (exp == 0)
			// avoid residual signal
			FEG.fractSave = 0;

		const s64 mac = -FEG.a0 * sample + FEG.b1 * FEG.prev1 - FEG.b2 * FEG.prev2 - FEG.fractSave;	// 20+COEF_BITS bits
		sample = mac >> COEF_BITS;
		FEG.fractSave = ((s64)sample << COEF_BITS) - mac;
		FEG.prev2 = FEG.prev1;
		sample = std::clamp(sample, -512 * 1024, 512 * 1024 - 1);
		FEG.prev1 = sample;
		return sample;
	}

	// A sample of a playing channel
	void Step(SampleType& mixl, SampleType& mixr, bool dspEnabled)
	{
		const SampleType fp = step.fp;
		SampleType sample = (FPMul(s0, 1024 - fp, 10) + FPMul(s1, fp, 10)) << 4;
		if (filtered)
			sample = lowPassFilter(sample);

		//Volume & Mixer processing
		//All attenuations are added together then applied and mixed :)
		const s32 *logtable = tl_lut + (attenuated ? alfo + (aegValue >> (EG_STEP_BITS + 2)) : 0);

		SampleType oLeft = FPMul<s64>(sample, logtable[attLeft], 19);	// 16 bits
		SampleType oRight = FPMul<s64>(sample, logtable[attRight], 19);	// 16 bits
		const SampleType oDsp = FPMul<s64>(sample, logtable[attDsp], 15);	// 20 bits

		clip_verify((s16)oLeft == oLeft);
		clip_verify((s16)oRight == oRight);
		clip_verify((oDsp << 12) >> 12 == oDsp);
		clip_verify((s64)sample * oLeft >= 0);
		clip_verify((s64)sample * oRight >= 0);
		clip_verify((s64)sample * oDsp >= 0);

		*dspOut += oDsp;
		if (oLeft + oRight == 0 && !dspEnabled)
			oLeft = oRight = oDsp >> 4;
		mixl += oLeft;
		mixr += oRight;

		aegValue += aegRate;
		if ((u32)aegValue >= aegLimit)
		{
			AegStep();
			if (!enabled)
				return;
		}
		if (filtered)
			FegStep();

		const u32 position = step.full + pitch;
		step.full = position & 1023;
		if (position > 1023)
			Advance(position >> 10);

		if (--lfoCounter == 0)
			LfoStep();
	}

	static void StepAll(SampleType& mixl, SampleType& mixr)
	{
		const bool dspEnabled = config::DSPEnabled;
		SampleType left = 0, right = 0;
		for (u64 channels = playing; channels != 0; channels &= channels - 1)
			Chans[__builtin_ctzll(channels)].Step(left, right, dspEnabled);
		mixl += left;
		mixr += right;
	}

	void SetAegState(EGState newstate)
	{
		AEG.state = newstate;
		if (newstate == EG_Release)
			ccd->KYONB = 0;
		UpdateAegStep();
		UpdatePlainEnd();
	}

	void UpdateAegStep()
	{
		switch (AEG.state)
		{
		case EG_Attack:
			// not at a constant rate: AegStep does all of it
			aegRate = 0;
			aegLimit = 0;
			break;
		case EG_Decay1:
			aegRate = AEG.Decay1Rate;
			aegLimit = AEG.Decay2Value << EG_STEP_BITS;
			break;
		case EG_Decay2:
			aegRate = AEG.Decay2Rate;
			aegLimit = 0x3FF << EG_STEP_BITS;
			break;
		case EG_Release:
			aegRate = AEG.ReleaseRate;
			aegLimit = 0x3FF << EG_STEP_BITS;
			break;
		}
	}

	u32 LoopEnd() const {
		// ADPCM long stream needs 4-sample alignment for LEA
		return format == ADPCM_STREAM ? loop.alignedLEA : loop.LEA;
	}

	// While both CA and the sample after it are below plainEnd, it only has to go on: else StreamStep
	void UpdatePlainEnd()
	{
		const bool endsAttack = ccd->LPSLNK && AEG.state == EG_Attack;
		plainEnd = endsAttack ? 0 : LoopEnd();
	}

	void SetFegState(EGState newstate)
	{
		FEG.state = newstate;
		if (newstate == EG_Attack)
		{
			FEG.SetValue(ccd->FLV0);
			FEG.prev1 = 0;
			FEG.prev2 = 0;
			FEG.fractSave = 0;
		}
	}

	void KEY_ON()
	{
		if (AEG.state != EG_Release)
			return;

		enable();

		// reset AEG
		SetAegState(EG_Attack);
		SetAegLevel(0x280);	// start value taken from HT

		// reset FEG
		SetFegState(EG_Attack);

		// reset sampling state
		CA = 0;
		step.full = 0;

		loop.looped = false;
		adpcm.Reset(this);

		switch (format)
		{
		case PCM16: StepDecodeSample<PCM16, true>(0); break;
		case PCM8: StepDecodeSample<PCM8, true>(0); break;
		case ADPCM: StepDecodeSample<ADPCM, true>(0); break;
		case ADPCM_STREAM: StepDecodeSample<ADPCM_STREAM, true>(0); break;
		case NOISE: StepDecodeSample<NOISE, true>(0); break;
		}
		key_printf("[%d] KEY_ON %s @ %g Hz, loop %d - AEG AR %d DC1R %d DC2V %d DC2R %d RR %d - KRS %d OCT %d FNS %d - SA %x LSA %x LEA %x",
				ChannelNumber, stream_names[ccd->PCMS], (44100.0 * update_rate) / 1024, ccd->LPCTL,
				ccd->AR, ccd->D1R, ccd->DL << 5, ccd->D2R, ccd->RR,
				ccd->KRS, ccd->OCT, ccd->FNS,
				SA, ccd->LSA, ccd->LEA);
	}

	void KEY_OFF()
	{
		if (AEG.state == EG_Release)
			return;
		key_printf("[%d] KEY_OFF -> Release", ChannelNumber);
		SetAegState(EG_Release);
		SetFegState(EG_Release);
	}

	//PCMS,SSCTL,LPCTL,LPSLNK
	void UpdateStreamStep()
	{
		format = ccd->SSCTL ? NOISE : (PCMSType)ccd->PCMS;
		adpcm.nextNibble = NotDecoded;
		UpdatePlainEnd();
	}
	//SA,PCMS
	void UpdateSA()
	{
		SA = (ccd->SA_hi << 16) | ccd->SA_low;
		if (ccd->PCMS == PCM16)
			SA &= ~1; //0: 16 bit
	}
	//LSA,LEA
	void UpdateLoop()
	{
		loop.LSA = ccd->LSA;
		loop.LEA = ccd->LEA;
		loop.alignedLEA = (loop.LEA + 3) & ~3;
		UpdatePlainEnd();
	}

	u32 EG_EffRate(u32 rate)
	{
		u32 effrate = rate * 2;
		if (ccd->KRS < 0xF) {
		    effrate += (ccd->FNS >> 9) & 1;
		    effrate += std::max<int>(0, (ccd->KRS + (ccd->OCT ^ 8) - 8) * 2);
		}
		return std::min(effrate, 0x3fu);
	}

	//D2R,D1R,AR,DL,RR,KRS, [OCT,FNS] for now
	void UpdateAEG()
	{
		AEG.AttackRate = AEG_ATT_SPS[EG_EffRate(ccd->AR)];
		AEG.Decay1Rate = AEG_DSR_SPS[EG_EffRate(ccd->D1R)];
		AEG.Decay2Value = ccd->DL<<5;
		AEG.Decay2Rate = AEG_DSR_SPS[EG_EffRate(ccd->D2R)];
		AEG.ReleaseRate = AEG_DSR_SPS[EG_EffRate(ccd->RR)];
		UpdateAegStep();
	}
	//OCT,FNS
	void UpdatePitch()
	{
		u32 oct = ccd->OCT;

		u32 update_rate = 1024 | ccd->FNS;
		if (oct & 8)
			update_rate >>= 16 - oct;
		else
			update_rate <<= oct;

		this->update_rate = update_rate;
		CalcPlfo();
	}

	//LFORE,LFOF,PLFOWS,PLFOS,ALFOWS,ALFOS
	void UpdateLFO(bool derivedState)
	{
		lfo.alfoType = (LFOType)ccd->ALFOWS;
		lfo.plfoType = (LFOType)ccd->PLFOWS;
		if (lfo.alfoType == LFOType::Random && lfo.plfoType == LFOType::Random)
		{
			// Ignore LFOF if both are random
			lfo.start_value = 1;
			lfoCounter = 1;
		}
		else
		{
			int N = ccd->LFOF;
			int S = N >> 2;
			int M = (~N) & 3;
			int G = 128 >> S;
			int L = (G - 1) << 2;
			int O = L + G * (M + 1);
			lfo.start_value = O;
			if (!derivedState)
				lfoCounter = O;
		}

		lfo.alfo_shft = 8 - ccd->ALFOS;

		lfo.plfo_scale = PLFO_Scales[ccd->PLFOS];

		if (ccd->LFORE && !derivedState)
		{
			lfo.state = 0;
			lfoCounter = lfo.start_value;
		}
		CalcAlfo();
		CalcPlfo();
		if (ccd->ALFOS != 0)
			aeg_printf("[%d] ALFO LFOF %d wave %d scale %d", ChannelNumber, ccd->LFOF, ccd->ALFOWS, ccd->ALFOS);
		if (ccd->PLFOS != 0)
			feg_printf("[%d] PLFO LFOF %d wave %d scale %d", ChannelNumber, ccd->LFOF, ccd->PLFOWS, ccd->PLFOS);
	}

	//ISEL
	void UpdateDSPMIX()
	{
		dspOut = &dsp::state.MIXS[ccd->ISEL];
	}
	//TL,DISDL,DIPAN,IMXL
	void UpdateAtts()
	{
		attenuated = !ccd->VOFF;
		u32 total_level = ccd->VOFF ? 0 : ccd->TL;
		u32 attFull = total_level + SendLevel[ccd->DISDL];
		u32 attPan = attFull + SendLevel[(~ccd->DIPAN) & 0xF];

		//0x1* -> R decreases
		if (ccd->DIPAN & 0x10)
		{
			attLeft = attFull;
			attRight = attPan;
		}
		else //0x0* -> L decreases
		{
			attLeft = attPan;
			attRight = attFull;
		}

		attDsp = total_level + SendLevel[ccd->IMXL];
	}

	//Q,FLV0,FLV1,FLV2,FLV3,FLV4,FAR,FD1R,FD2R,FRR, LPOFF
	void UpdateFEG()
	{
		FEG.coefValue = NoCoefs;
		filtered = ccd->LPOFF == 0
				&& (ccd->FLV0 < 0x1ff8 || ccd->FLV1 < 0x1ff8
						|| ccd->FLV2 < 0x1ff8 || ccd->FLV3 < 0x1ff8
						|| ccd->FLV4 < 0x1ff8 || ccd->Q != 4);
		if (!filtered)
			return;
		if (!quiet)
			feg_printf("FEG active channel %d Q %d FLV: %04d %04d %04d %04d %04d AR %02d FD1R %02d FD2R %02d FRR %02d",
					ChannelNumber, ccd->Q,
					ccd->FLV0, ccd->FLV1, ccd->FLV2, ccd->FLV3, ccd->FLV4,
					ccd->FAR, ccd->FD1R, ccd->FD2R, ccd->FRR);
		FEG.q = qtable[ccd->Q];
		FEG.AttackRate = FEG_SPS[EG_EffRate(ccd->FAR)];
		FEG.Decay1Rate = FEG_SPS[EG_EffRate(ccd->FD1R)];
		FEG.Decay2Rate = FEG_SPS[EG_EffRate(ccd->FD2R)];
		FEG.ReleaseRate = FEG_SPS[EG_EffRate(ccd->FRR)];
	}
	
	void RegWrite(u32 offset, int size)
	{
		switch (offset)
		{
		case 0x00: // PCMS, SA
		case 0x01: // KYONEX, KYONB, SSCTL, LPCTL, PCMS
			UpdateStreamStep();
			if (offset == 0 || size == 2)
				UpdateSA();
			if ((offset == 1 || size == 2) && ccd->KYONEX)
			{
				ccd->KYONEX=0;
				for (ChannelEx& channel : Chans)
				{
					if (channel.ccd->KYONB)
						channel.KEY_ON();
					else
						channel.KEY_OFF();
				}
			}
			break;

		case 0x04: // SA
		case 0x05: // SA
			UpdateSA();
			break;

		case 0x08://LSA
		case 0x09://LSA
		case 0x0C://LEA
		case 0x0D://LEA
			UpdateLoop();
			break;

		case 0x10://D1R,AR
		case 0x11://D2R,D1R
			UpdateAEG();
			break;

		case 0x14://RR,DL
		case 0x15://DL,KRS,LPSLINK
			UpdateStreamStep();
			UpdateAEG();
			break;

		case 0x18://FNS
		case 0x19://FNS,OCT
			UpdatePitch();
			UpdateAEG();
			UpdateFEG();
			break;

		case 0x1C://ALFOS,ALFOWS,PLFOS
		case 0x1D://PLFOWS,LFOF,LFORE
			UpdateLFO(false);
			break;

		case 0x20://ISEL,IMXL
		//case 0x21://nothing here !
			UpdateDSPMIX();
			UpdateAtts();
			break;

		case 0x24://DIPAN
		case 0x25://DISDL
			UpdateAtts();
			break;

		case 0x28://Q, LPOFF, VOFF
		case 0x29://TL
			if (size == 2 || offset == 0x28)
				UpdateFEG();
			UpdateAtts();
			break;

		case 0x2C: //FLV0
		case 0x2D: //FLV0
		case 0x30: //FLV1
		case 0x31: //FLV1
		case 0x34: //FLV2
		case 0x35: //FLV2
		case 0x38: //FLV3
		case 0x39: //FLV3
		case 0x3C: //FLV4
		case 0x3D: //FLV4
		case 0x40: //FD1R
		case 0x41: //FAR
		case 0x44: //FRR
		case 0x45: //FD2R
			UpdateFEG();
			break;

		}
	} 

	static void initAll() {
		for (std::size_t i = 0; i < std::size(Chans); i++)
			Chans[i].Init(i, aica_reg);
	}
};

static inline SampleType DecodeADPCM(u32 sample, s32 prev, s32& quant)
{
	u32 data = sample & 7;

	/*(1 - 2 * L4) * (L3 + L2/2 +L1/4 + 1/8) * quantized width (Dn) + decode value (Xn - 1) */
	SampleType rv = (quant * (s32)(2 * data + 1)) >> 3;
	if (rv > 0x7FFF)
		rv = 0x7FFF;
	rv = (sample & 8) ? prev - rv : prev + rv;

	quant = (quant * adpcm_qs[data]) >> 8;
	quant = std::clamp(quant, 127, 24576);

	return std::clamp(rv, -32768, 32767);
}

template<typename T>
static T readAicaRam(u32 addr) {
	return *(const T *)&aica_ram[addr & ARAM_MASK & ~(sizeof(T) - 1)];
}

template<PCMSType PCMS, bool Last>
void ChannelEx::StepDecodeSample(u32 CA)
{
	// Only ADPCM needs all intermediate samples to be decoded
	if constexpr (!Last && (PCMS == PCM16 || PCMS == PCM8 || PCMS == NOISE))
		return;

	u32 next_addr = CA + 1;
	const u32 lea = PCMS == ADPCM_STREAM ? loop.alignedLEA : loop.LEA;
	if (next_addr >= lea && lea > loop.LSA)
		next_addr = loop.LSA;

	SampleType s0, s1;
	switch(PCMS)
	{
	case NOISE:
		noise_state = noise_state * RAND_FACTOR + RAND_TERM;
		s0 = noise_state;
		s0 >>= 16;
		noise_state = noise_state * RAND_FACTOR + RAND_TERM;
		s1 = noise_state;
		s1 >>= 16;
		break;

	case PCM16:
		s0 = readAicaRam<s16>(SA + CA * 2);
		s1 = readAicaRam<s16>(SA + next_addr * 2);
		break;

	case PCM8:
		s0 = readAicaRam<s8>(SA + CA) << 8;
		s1 = readAicaRam<s8>(SA + next_addr) << 8;
		break;

	case ADPCM:
	case ADPCM_STREAM:
		{
			u8 ad1 = readAicaRam<u8>(SA + (CA >> 1));
			u8 ad2 = readAicaRam<u8>(SA + (next_addr >> 1));

			ad1 >>= (CA & 1) * 4;
			ad2 >>= (next_addr & 1) * 4;

			ad1 &= 0xF;
			ad2 &= 0xF;

			s32 q = adpcm.last_quant;
			if (CA == loop.LSA)
			{
				if (!adpcm.in_loop)
				{
					adpcm.in_loop = true;
					adpcm.loopstart_quant = q;
					adpcm.loopstart_prev_sample = this->s0;
				}
				else if (PCMS == ADPCM)
				{
					q = adpcm.loopstart_quant;
					this->s0 = adpcm.loopstart_prev_sample;
				}
			}
			s0 = DecodeADPCM(ad1, this->s0, q);
			adpcm.last_quant = q;
			if constexpr (Last)
			{
				SampleType prev = s0;
				if (PCMS == ADPCM && next_addr == loop.LSA && adpcm.in_loop)
				{
					q = adpcm.loopstart_quant;
					prev = adpcm.loopstart_prev_sample;
				}
				s1 = DecodeADPCM(ad2, prev, q);
			}
			else {
				s1 = 0;
			}
		}
		break;
	}
	
	this->s0 = s0;
	this->s1 = s1;
}

// CA goes on by so many samples, past the end of the sound or its loop, or of the attack linked to it
template<PCMSType PCMS>
void ChannelEx::StreamStep(u32 count)
{
	adpcm.nextNibble = NotDecoded;
	while (count > 0)
	{
		count--;

		u32 CA = this->CA + 1;
		const u32 lea = PCMS == ADPCM_STREAM ? loop.alignedLEA : loop.LEA;

		if (ccd->LPSLNK && AEG.state == EG_Attack && CA >= loop.LSA)
		{
			step_printf("[%d]LPSLNK : Switching to EG_Decay1 %X", ChannelNumber, AegLevel());
			SetAegState(EG_Decay1);
		}

		if (CA >= lea)
		{
			if (loop.LSA > lea)
			{
				// When LSA > LEA, aica won't stop when reaching LEA but will continue until LSA.
				// It will then reset CA to 0 and stop playing, even for looping sounds.
				if (CA >= loop.LSA)
				{
					loop.looped = 1;
					CA = 0;
					disable();
				}
			}
			else
			{
				loop.looped = 1;
				if (!ccd->LPCTL)
				{
					CA = 0;
					disable();
				}
				else
				{
					CA = loop.LSA;
					key_printf("[%d]LPCTL : Looping LSA %x LEA %x AEG %x", ChannelNumber, loop.LSA, loop.LEA, AegLevel());
				}
			}
		}

		this->CA = CA;

		//keep adpcm up to date
		if (count == 0)
			StepDecodeSample<PCMS, true>(CA);
		else
			StepDecodeSample<PCMS, false>(CA);
	}
}

// The same with nothing in the way: neither these samples nor the one after them is the loop's start or past the end
void ChannelEx::DecodePlainADPCM(u32 count)
{
	const u8 * const ram = &aica_ram[0];
	const auto nibbleAt = [this, ram](u32 position) -> u32 {
		return (ram[(SA + (position >> 1)) & ARAM_MASK] >> ((position & 1) * 4)) & 0xF;
	};
	SampleType sample = s0;
	s32 quant = adpcm.last_quant;
	u32 position = CA + 1;
	const u32 nibble = nibbleAt(position);
	if (nibble == adpcm.nextNibble)
	{
		sample = s1;
		quant = adpcm.nextQuant;
	}
	else
		sample = DecodeADPCM(nibble, sample, quant);
	while (--count > 0)
		sample = DecodeADPCM(nibbleAt(++position), sample, quant);
	CA = position;
	s0 = sample;
	adpcm.last_quant = quant;

	const u32 next = nibbleAt(position + 1);
	s1 = DecodeADPCM(next, sample, quant);
	adpcm.nextNibble = next;
	adpcm.nextQuant = quant;
}

inline void ChannelEx::Advance(u32 count)
{
	const u32 position = CA + count;
	const bool plain = position + 1 < plainEnd;
	switch (format)
	{
	case PCM16:
		if (!plain)
			return StreamStep<PCM16>(count);
		CA = position;
		s0 = readAicaRam<s16>(SA + position * 2);
		s1 = readAicaRam<s16>(SA + position * 2 + 2);
		break;
	case PCM8:
		if (!plain)
			return StreamStep<PCM8>(count);
		CA = position;
		s0 = readAicaRam<s8>(SA + position) << 8;
		s1 = readAicaRam<s8>(SA + position + 1) << 8;
		break;
	case ADPCM:
		if (!plain || loop.LSA - (CA + 1) <= count)
			return StreamStep<ADPCM>(count);
		DecodePlainADPCM(count);
		break;
	case ADPCM_STREAM:
		if (!plain || loop.LSA - (CA + 1) <= count)
			return StreamStep<ADPCM_STREAM>(count);
		DecodePlainADPCM(count);
		break;
	case NOISE:
		StreamStep<NOISE>(count);
		break;
	}
}

static u8 LfoWave(LFOType type, u8 state)
{
	switch (type)
	{
	case LFOType::Sawtooth:
		return state;
	case LFOType::Square:
		return state & 0x80 ? 255 : 0;
	case LFOType::Triangle:
		return ((state & 0x7f) ^ (state & 0x80 ? 0x7F : 0)) << 1;
	case LFOType::Random:
	default:
		return state * RAND_FACTOR + RAND_TERM;
	}
}

void ChannelEx::CalcAlfo() {
	alfo = LfoWave(lfo.alfoType, lfo.state) >> lfo.alfo_shft;
}

void ChannelEx::CalcPlfo() {
	pitch = FPMul(update_rate, (u32)lfo.plfo_scale[LfoWave(lfo.plfoType, lfo.state)], 10);
}

// (between these steps the waves stay: the random one is made from the state too)
void ChannelEx::LfoStep()
{
	lfo.state++;
	lfoCounter = lfo.start_value;
	CalcAlfo();
	CalcPlfo();
}

// The envelope has come to where its state may end, or is in the attack
void ChannelEx::AegStep()
{
	switch (AEG.state)
	{
	case EG_Attack:
		if (AEG.AttackRate != 0)
		{
			aegValue -= (((u64)aegValue << AEG_ATTACK_SHIFT) / AEG.AttackRate) + 1;
			if (AegLevel() <= 0)
			{
				if (!ccd->LPSLNK)
				{
					aeg_printf("[%d]AEG_step : Switching to EG_Decay1", ChannelNumber);
					SetAegState(EG_Decay1);
				}
				SetAegLevel(0);
			}
		}
		break;
	case EG_Decay1:
		if ((u32)AegLevel() >= AEG.Decay2Value)
		{
			aeg_printf("[%d]AEG_step : Switching to EG_Decay2", ChannelNumber);
			SetAegState(EG_Decay2);
		}
		break;
	case EG_Decay2:
		if (AegLevel() >= 0x3FF)
		{
			aeg_printf("[%d]AEG_step : Switching to EG_Release", ChannelNumber);
			SetAegLevel(0x3FF);
			SetAegState(EG_Release);
		}
		break;
	case EG_Release: //only on key_off
		if (AegLevel() >= 0x3FF)
		{
			aeg_printf("[%d]AEG_step : EG_Release End @ %x", ChannelNumber, AegLevel());
			disable();
		}
		break;
	}
}

void ChannelEx::FegStep()
{
	u32 delta;
	u32 target;
	switch (FEG.state)
	{
	case EG_Attack:
		delta = FEG.AttackRate;
		target = ccd->FLV1;
		break;
	case EG_Decay1:
		delta = FEG.Decay1Rate;
		target = ccd->FLV2;
		break;
	case EG_Decay2:
		delta = FEG.Decay2Rate;
		target = ccd->FLV3;
		break;
	case EG_Release:
	default:
		delta = FEG.ReleaseRate;
		target = ccd->FLV4;
		break;
	}
	target <<= EG_STEP_BITS;
	if (FEG.value < target)
		FEG.value += std::min(delta, target - FEG.value);
	else if (FEG.value > target)
		FEG.value -= std::min(delta, FEG.value - target);
	else if (FEG.state < EG_Decay2)
	{
		feg_printf("[%d]FEG_step : Switching to next state: %d Freq %d", ChannelNumber, (int)FEG.state + 1, target >> EG_STEP_BITS);
		SetFegState((EGState)((int)FEG.state + 1));
	}
}

static u32 CalcEgSteps(float t)
{
	const double eg_allsteps = 1024 * (1 << EG_STEP_BITS) - 1;

	if (t < 0)
		return 0;
	if (t == 0)
		return (u32)eg_allsteps;

	//44.1*ms = samples
	double scnt = 44.1 * t;
	double steps = eg_allsteps / scnt;
	return (u32)lround(steps);
}
static u32 CalcAttackEgSteps(float t)
{
	if (t < 0)
		return 0;
	if (t == 0)
		return 1 << AEG_ATTACK_SHIFT;

	//44.1*ms = samples
	double scnt = 44.1 * t;
	double factor = (1.0 / (1.0 - 1.0 / pow(0x280, 1.0 / scnt))) * (1 << AEG_ATTACK_SHIFT);

	return (u32)lround(factor);
}

static void staticinitialise()
{
	for (std::size_t i = 1; i < std::size(volume_lut); i++)
		volume_lut[i] = (s32)((1 << 15) / pow(2.0, (15 - i) / 2.0));

	for (int i = 0; i < 256; i++)
		tl_lut[i] = (s32)((1 << 15) / pow(2.0, i / 16.0));
	//tl entries from 256 on are 0

	for (int i = 0; i < 64; i++)
	{
		AEG_ATT_SPS[i] = CalcAttackEgSteps(AEG_Attack_Time[i]);
		AEG_DSR_SPS[i] = CalcEgSteps(AEG_DSR_Time[i]);
		// The AEG range is 1024, while the FEG range is 8192.
		// So decay times are x8 greater for FEG than AEG
		// instead of x4 as mentioned in the doc.
		// However it sounds better this way.
		FEG_SPS[i] = AEG_DSR_SPS[i];
	}

	for (int s = 0; s < 8; s++)
	{
		float limit = PLFOS_Scale[s];
		for (int i = -128; i < 128; i++)
			PLFO_Scales[s][i + 128] = (int)(1024.f * powf(2.f, limit * i / 128.f / 1200.f));
}
}
static OnLoad staticInit(staticinitialise);

ChannelEx ChannelEx::Chans[64];
u64 ChannelEx::playing;

#define Chans ChannelEx::Chans

void init()
{
	ChannelEx::initAll();
	beep.init();
	dsp::init();
}

void term()
{
	dsp::term();
}

void WriteChannelReg(u32 channel, u32 reg, int size)
{
	Chans[channel].RegWrite(reg, size);
}

void ReadCommonReg(u32 reg,bool byte)
{
	switch(reg)
	{
	case 0x2808:
	case 0x2809:
		if (!midiSendBuffer.empty())
		{
			if (!byte || reg == 0x2808)
			{
				CommonData->MIBUF = midiSendBuffer.front();
				midiSendBuffer.pop_front();
			}
			CommonData->MIEMP = 0;
			CommonData->MIFUL = 1;
		}
		else
		{
			CommonData->MIEMP = 1;
			CommonData->MIFUL = 0;
		}
		CommonData->MIOVF = 0;
		CommonData->MOEMP = 1;
		CommonData->MOFUL = 0;
		break;
	case 0x2810: // EG, SGC, LP
	case 0x2811:
		{
			ChannelEx& channel = Chans[CommonData->MSLC];
			
			CommonData->LP = channel.loop.looped;
			if (CommonData->AFSEL == 1)
				WARN_LOG(AICA, "FEG monitor (AFSEL=1) not supported");
			s32 aeg = channel.AegLevel();
			if (aeg > 0x3BF)
				CommonData->EG = 0x1FFF;
			else
				CommonData->EG = aeg; //AEG is only 10 bits, FEG is 13 bits
			CommonData->SGC = channel.AEG.state;

			if (!byte || reg == 0x2811)
				channel.loop.looped = 0;
		}
		break;
	case 0x2814: //CA
	case 0x2815: //CA
		{
			const ChannelEx& channel = Chans[CommonData->MSLC];
			CommonData->CA = channel.CA;
			// This helps VC 2K sport games, which don't detect the end of a sound when CA is too close to LEA.
			// Not sure how real hw works but simple tests show it's difficult to get any CA higher than LEA-60 if not worse.
			if (channel.loop.LEA > channel.loop.LSA && channel.loop.LEA > 3)
				CommonData->CA = std::min(CommonData->CA, channel.loop.LEA - 3);
		}
		break;
	}
}

void vmuBeep(int on, int period)
{
	beep.update(on, period);
}

constexpr int CDDA_SIZE = 2352 / 2;
static s16 cdda_sector[CDDA_SIZE];
static u32 cdda_index = CDDA_SIZE;

void AICA_Sample()
{
	SampleType mixl,mixr;
	mixl = 0;
	mixr = 0;
	memset(dsp::state.MIXS, 0, sizeof(dsp::state.MIXS));

	ChannelEx::StepAll(mixl,mixr);
	
	//OK , generated all Channels  , now DSP/ect + final mix ;p
	//CDDA EXTS input
	
	if (cdda_index >= CDDA_SIZE)
	{
		cdda_index = 0;
		libCore_CDDA_Sector(cdda_sector);
	}
	s32 EXTS0L = cdda_sector[cdda_index];
	s32 EXTS0R = cdda_sector[cdda_index+1];
	cdda_index += 2;

	//Final MIX ..
	//Add CDDA / DSP effect(s)

	//CDDA
	if ((EXTS0L | EXTS0R) != 0)
	{
		VolumePan(EXTS0L, dsp_out_vol[16].EFSDL, dsp_out_vol[16].EFPAN, mixl, mixr);
		VolumePan(EXTS0R, dsp_out_vol[17].EFSDL, dsp_out_vol[17].EFPAN, mixl, mixr);
	}

	DSPData->EXTS[0] = EXTS0L;
	DSPData->EXTS[1] = EXTS0R;

	if (config::DSPEnabled)
	{
		dsp::step();

		for (int i = 0; i < 16; i++)
			VolumePan(*(s16*)&DSPData->EFREG[i], dsp_out_vol[i].EFSDL, dsp_out_vol[i].EFPAN, mixl, mixr);
	}

#ifdef LIBRETRO
	if (settings.aica.muteAudio)
#else
	if (settings.input.fastForwardMode || settings.aica.muteAudio)
#endif
		return;

	if (config::VmuSound)
	{
		SampleType b = beep.getSample();
		mixl += b;
		mixr += b;
	}

	// Mono
	if (CommonData->Mono)
		mixl = mixr = FPs(mixl + mixr, 1);
	
	//MVOL !
	//we want to make sure mix* is *At least* 23 bits wide here, so 64 bit mul !
	u32 mvol = CommonData->MVOL;
	s32 val = volume_lut[mvol];
	mixl = (s32)FPMul<s64>(mixl, val, 15);
	mixr = (s32)FPMul<s64>(mixr, val, 15);

	if (CommonData->DAC18B)
	{
		//If 18 bit output , make it 16b :p
		mixl = FPs(mixl, 2);
		mixr = FPs(mixr, 2);
	}

	//Sample is ready ! clip/saturate and store :}

#ifdef CLIP_WARN
	if ((s16)mixl != mixl || (s16)mixr != mixr)
		printf("Clipped mixl %d mixr %d\n", mixl, mixr);
#endif

	mixl = std::clamp(mixl, -32768, 32767);
	mixr = std::clamp(mixr, -32768, 32767);

	WriteSample(mixr, mixl);
}

void serialize(Serializer& ser)
{
	for (const ChannelEx& channel : Chans)
	{
		ser << channel.SA;
		ser << channel.CA;
		ser << channel.step;
		ser << channel.s0;
		ser << channel.s1;
		ser << channel.loop.looped;
		ser << channel.adpcm.last_quant;
		ser << channel.adpcm.loopstart_quant;
		ser << channel.adpcm.loopstart_prev_sample;
		ser << channel.adpcm.in_loop;
		ser << channel.noise_state;

		ser << channel.aegValue;
		ser << channel.AEG.state;
		ser << channel.FEG.value;
		ser << channel.FEG.state;
		ser << channel.FEG.prev1;
		ser << channel.FEG.prev2;
		ser << channel.FEG.fractSave;

		ser << channel.lfoCounter;
		ser << channel.lfo.state;
		ser << channel.enabled;
	}
	beep.serialize(ser);
	ser << cdda_sector;
	ser << cdda_index;
	ser << (u32)midiSendBuffer.size();
	for (u8 b : midiSendBuffer)
		ser << b;
}

void deserialize(Deserializer& deser)
{
	for (ChannelEx& channel : Chans)
	{
		channel.quiet = true;
		deser >> channel.SA;
		deser >> channel.CA;
		deser >> channel.step;
		channel.UpdatePitch();
		deser >> channel.s0;
		deser >> channel.s1;
		deser >> channel.loop.looped;
		channel.UpdateLoop();
		deser >> channel.adpcm.last_quant;
		deser >> channel.adpcm.loopstart_quant;
		deser >> channel.adpcm.loopstart_prev_sample;
		deser >> channel.adpcm.in_loop;
		deser >> channel.noise_state;
		channel.UpdateAtts();
		channel.UpdateDSPMIX();

		deser >> channel.aegValue;
		channel.aegValue = std::clamp(channel.aegValue, 0, 0x3FF << EG_STEP_BITS);
		deser >> channel.AEG.state;
		channel.SetAegState(channel.AEG.state);
		channel.UpdateAEG();
		deser >> channel.FEG.value;
		deser >> channel.FEG.state;
		deser >> channel.FEG.prev1;
		deser >> channel.FEG.prev2;
		if (deser.version() >= Deserializer::V56) {
			deser >> channel.FEG.fractSave;
		}
		else
		{
			channel.FEG.fractSave = 0;
			channel.FEG.prev1 = 0;
			channel.FEG.prev2 = 0;
		}
		channel.SetFegState(channel.FEG.state);
		channel.UpdateFEG();
		channel.UpdateStreamStep();

		deser >> channel.lfoCounter;
		deser >> channel.lfo.state;
		channel.UpdateLFO(true);
		deser >> channel.enabled;
		channel.SetEnabled(channel.enabled);
		channel.quiet = false;
	}
	beep.deserialize(deser);
	deser >> cdda_sector;
	deser >> cdda_index;
	midiSendBuffer.clear();
	if (deser.version() >= Deserializer::V28)
	{
		u32 size;
		deser >> size;
		for (u32 i = 0; i < size; i++)
		{
			u8 b;
			deser >> b;
			midiSendBuffer.push_back(b);
		}
	}
}

} // namespace aica::sgc
