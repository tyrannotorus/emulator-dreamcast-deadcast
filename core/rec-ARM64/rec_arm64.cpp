// From Flycast, changed for Deadcast by tyrannotorus since 2026-10-30: https://github.com/tyrannotorus/emulator-dreamcast-deadcast
// Changes: Copyright 2026 tyrannotorus
/*
	Copyright 2019 flyinghead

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
 */

#include "types.h"

#if FEAT_SHREC == DYNAREC_JIT && HOST_CPU == CPU_ARM64

#ifndef _M_ARM64
#include <unistd.h>
#endif
#include <list>
#include <map>
#include <set>
#include <unordered_set>

#include "hw/pvr/ta_ctx.h"	// (before vixl's names: s8 and others)
#include <aarch64/macro-assembler-aarch64.h>
using namespace vixl::aarch64;

//#define NO_BLOCK_LINKING

#include "hw/sh4/sh4_opcode_list.h"

#include "hw/sh4/sh4_mmr.h"
#include "hw/sh4/sh4_interrupts.h"
#include "arm64_unwind.h"
#include "hw/sh4/sh4_core.h"
#include "hw/sh4/dyna/ngen.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_rom.h"
#include "arm64_regalloc.h"
#include "arm64_sequences.h"
#include "hw/mem/addrspace.h"
#include "oslib/virtmem.h"
#include "emulator.h"
#include "deadcast/waitloops.h"
#include "deadcast/profiler.h"
#include "deadcast/mmuwindows.h"

struct DynaRBI : RuntimeBlockInfo
{
	DynaRBI(Sh4Context& sh4ctx, Sh4CodeBuffer& codeBuffer)
	: sh4ctx(sh4ctx), codeBuffer(codeBuffer) {}
	u32 Relink() override;

private:
	Sh4Context& sh4ctx;
	Sh4CodeBuffer& codeBuffer;
};

static u64 jmp_stack;
static Arm64UnwindInfo unwinder;

static void (*mainloop)(void *context);
static void (*handleException)();

struct DynaCode;

static DynaCode *arm64_intc_sched;
static DynaCode *arm64_no_update;
static DynaCode *blockCheckFail;
static DynaCode *checkBlockAddr;
static DynaCode *checkBlockFpu;
static DynaCode *linkBlockGenericStub;
static DynaCode *linkBlockBranchStub;
static DynaCode *linkBlockNextStub;
static DynaCode *writeStoreQueue32;
// Deadcast: R0-R15, T and FR0-FR15 pinned in host registers (arm64_regalloc.h), for the main loop as generated
// and the blocks compiled for it: with a window for the accesses, the dynarec's without the MMU (addrspace.h),
// the ASID's under it (deadcast/mmuwindows.h). Under the MMU, C that may raise an SH4 exception is called
// through the full thunk, which leaves the context complete; the exception's re-entry loads them again.
static bool pinnedRegs;
// Deadcast: how translated code calls C while registers are pinned: callThunk calls x16, the others one
// function each (rewrite() turns a faulting access into a call to one). The memory handlers' and
// lightThunk (the store queue flush) are light: they keep only the host registers C may change.
static DynaCode *callThunk;
static DynaCode *lightThunk;
// Deadcast: a store queue's flush (pref) while R0-R15 and T are pinned: the TA's polygon FIFO fed right
// there, the rest through the handler (GenMainloop)
static DynaCode *sqFlush;
// Deadcast: the same under the MMU: the store queue's address translated through its ASID's last page
// (sqPages), to the TA's polygon FIFO right there, anything else through sqWriteMmuTry; returns w0 0, else
// 1 when translating raises an exception (shop_pref then raises it, the context completed first)
static DynaCode *sqFlushMmu;
// Deadcast: while registers are pinned: SR and FPSCR as just written (shop_sync_sr, shop_sync_fpscr), C called only for
// a change of register bank, or of rounding (GenMainloop)
static DynaCode *srSync;
static DynaCode *fpscrSync;
// Deadcast: the SH4 addresses of stores seen writing to the store queues: compiled inline, straight to sq_buffer
static std::unordered_set<u32> sqStoreSites;
// Deadcast: the SH4 addresses of loads seen reading a timer's count, and the address read: compiled inline
static std::unordered_map<u32, u32> tmuReadSites;
extern s64 *const tmuChBase;
extern u64 *const tmuMask;
extern u32 *const tmuShift;

// Deadcast: the TMU channel whose count (TCNT0-2) the address is, else -1
static int tmuChannel(u32 addr)
{
	switch (addr & 0x1FFFFFFF)
	{
	case TMU_TCNT0_addr: return 0;
	case TMU_TCNT1_addr: return 1;
	case TMU_TCNT2_addr: return 2;
	default: return -1;
	}
}
// the TA's, for it (ta.cpp): the transitions to handle
void DYNACALL ta_vtx_handle(u32 trans);
static std::vector<std::pair<uintptr_t, DynaCode *>> callThunks;

// Deadcast: MMU accesses the window could not do (the stubs, genMmuAccessStubs): translated, raising
// the exception if any, RAM mapped into the window for next time, the rest through the handlers.
// Store queue writes go to the store queues.
static bool isRam(u32 paddr) {
	return (paddr & 0x1C000000) == 0x0C000000;
}
static u32 handlerAddress(u32 vaddr, u32 paddr) {
	return (vaddr & 0x80000000) != 0 ? vaddr : paddr;
}
template<typename T>
static T mmuRead(u32 vaddr, u32 pc)
{
	const u32 paddr = mmuDynarecLookup(vaddr, 0, pc);
	if (isRam(paddr))
	{
		mmuwin::mapPage(vaddr, paddr);
		T value;
		memcpy(&value, addrspace::ram_base + 0x0C000000 + (paddr & RAM_MASK), sizeof(T));
		return value;
	}
	return addrspace::readt<T>(handlerAddress(vaddr, paddr));
}
static u32 DYNACALL mmuRead8(u32 vaddr, u32 pc) {
	return (int32_t)(int8_t)mmuRead<u8>(vaddr, pc);
}
static u32 DYNACALL mmuRead16(u32 vaddr, u32 pc) {
	return (int32_t)(int16_t)mmuRead<u16>(vaddr, pc);
}
static u32 DYNACALL mmuRead32(u32 vaddr, u32 pc) {
	return mmuRead<u32>(vaddr, pc);
}
static u64 DYNACALL mmuRead64(u32 vaddr, u32 pc) {
	return mmuRead<u64>(vaddr, pc);
}
template<typename T>
static void mmuWrite(u32 vaddr, u32 pc, T data)
{
	if (sizeof(T) >= 4 && (vaddr >> 26) == 0x38)
	{
		memcpy((u8 *)&p_sh4rcb->cntx + (vaddr & 0x3f), &data, sizeof(data));	// sq_buffer
		return;
	}
	const u32 paddr = mmuDynarecLookup(vaddr, 1, pc);
	if (isRam(paddr))
	{
		mmuwin::mapPage(vaddr, paddr);
		// a code page's protection faults, as any store to it (bm_RamWriteAccess)
		memcpy(addrspace::ram_base + 0x0C000000 + (paddr & RAM_MASK), &data, sizeof(T));
		return;
	}
	addrspace::writet<T>(handlerAddress(vaddr, paddr), data);
}
static void DYNACALL mmuWrite8(u32 vaddr, u32 pc, u32 data) {
	mmuWrite<u8>(vaddr, pc, data);
}
static void DYNACALL mmuWrite16(u32 vaddr, u32 pc, u32 data) {
	mmuWrite<u16>(vaddr, pc, data);
}
static void DYNACALL mmuWrite32(u32 vaddr, u32 pc, u32 data) {
	mmuWrite<u32>(vaddr, pc, data);
}
static void DYNACALL mmuWrite64(u32 vaddr, u32 pc, u64 data) {
	mmuWrite<u64>(vaddr, pc, data);
}
static DynaCode *writeStoreQueue64;

static void jitWriteProtect(Sh4CodeBuffer &codeBuffer, bool enable)
{
#ifdef TARGET_IPHONE
    if (enable)
    	virtmem::region_set_exec(codeBuffer.getBase(), codeBuffer.getSize());
    else
    	virtmem::region_unlock(codeBuffer.getBase(), codeBuffer.getSize());
#else
    JITWriteProtect(enable);
#endif
}

static void interpreter_fallback(Sh4Context *ctx, u16 op, OpCallFP *oph, u32 pc)
{
	try {
		oph(ctx, op);
	} catch (SH4ThrownException& ex) {
		if (pc & 1)
		{
			// Delay slot
			AdjustDelaySlotException(ex);
			pc--;
		}
		Do_Exception(pc, ex.expEvn);
		handleException();
	}
}

static void do_sqw_mmu_no_ex(u32 addr, Sh4Context *ctx, u32 pc)
{
	try {
		ctx->doSqWrite(addr, ctx);
	} catch (SH4ThrownException& ex) {
		if (pc & 1)
		{
			// Delay slot
			AdjustDelaySlotException(ex);
			pc--;
		}
		Do_Exception(pc, ex.expEvn);
		handleException();
	}
}

static void flushCode(void *start, void *end) {
	virtmem::flush_cache(CC_RW2RX(start), CC_RW2RX(end), start, end);
}

// Deadcast: a block's exits to known addresses (BranchBlock, NextBlock). In its code a branch each, straight to the block there
// when linked to it, else to the exit's part out of line (exitAway, exitAwaySize instructions each): the stub that links it
// on first use (rdv_LinkBlock), or for a link that cannot be, there and on. Written by hand: links come and go all the time.
constexpr int ExitAwaySize = 3;
constexpr int DispatchExitSize = 9;		// Deadcast: under the MMU (writeDispatch)

constexpr u32 Nop = 0xD503201F;

static int knownExits(const RuntimeBlockInfo *block)
{
	switch (block->BlockType)
	{
	case BET_StaticJump:
	case BET_StaticCall:
	case BET_StaticIntr:	// with no interrupt pending (genExit)
		return 1;
	case BET_Cond_0:
	case BET_Cond_1:
		return 2;
	default:
		return 0;
	}
}

static u32 branchTo(const u32 *from, const void *to)
{
	const ptrdiff_t distance = (const u32 *)to - from;
	verify(distance >= -(1 << 25) && distance < (1 << 25));
	return 0x14000000 | ((u32)distance & 0x3FFFFFF);
}

// Deadcast: where an exit to target enters the block it is linked to, else null. Under the MMU, past the pc check, which
// passes, the pc not stored: nothing reads the context's pc before a block's exit stores it: its interrupt check, its
// accesses' exceptions and its interpreter fallbacks are given theirs (as without the MMU, whose linked exits store none)
static const u32 *linkedEntry(const RuntimeBlockInfo *block, u32 target, const RuntimeBlockInfo *linked)
{
	if (linked == nullptr || (mmu_enabled() && linked->vaddr != target))
		return nullptr;
	const u32 checks = !mmu_enabled() ? 0 : block->keepsFpu ? linked->fpuCheckSize : linked->pcCheckSize;
	return (const u32 *)((const u8 *)linked->code + checks);
}

// Deadcast: under the MMU, an exit that cannot be linked (the target's page may be mapped elsewhere): the lookup the
// main loop makes for a pc (genDispatchLookup), its entry known, and a branch of this exit's own to the code
static void writeDispatch(u32 *p, u32 target)
{
	const u32 offset = (((target ^ (target >> 14)) >> 1) & (MmuDispatchEntries - 1)) * sizeof(MmuDispatchEntry);
	static_assert(mmuwin::DispatchCacheOffset % 0x1000 == 0 && mmuwin::DispatchCacheOffset >> 12 < 0x1000);
	p[2] = 0xD1400002 | ((mmuwin::DispatchCacheOffset >> 12) - (offset >> 12)) << 10 | 27 << 5;		// sub x2, x27, #.., lsl 12
	const u32 inPage = offset & 0xFFF;
	p[3] = 0xB9400043 | inPage / 4 << 10;			// ldr w3, [x2, vaddr]
	p[4] = 0xF9400040 | (inPage + 8) / 8 << 10;		// ldr x0, [x2, code]
	p[5] = 0x6B1D007F;								// cmp w3, w29
	p[6] = 0x54000041;								// b.ne 2 on
	p[7] = 0xD61F0000;								// br x0
	p[8] = branchTo(p + 8, arm64_no_update);
}

static void writeExitAway(u32 *p, const RuntimeBlockInfo *block, u32 target, const RuntimeBlockInfo *linked, const DynaCode *linkStub, bool cpuRunning)
{
	if (const u32 *entry = linkedEntry(block, target, linked))
	{
		*p = branchTo(p, entry);
		return;
	}
	// The CpuRunning test is needed when transitioning to disabled mmu
	if (linked == nullptr && cpuRunning && (!mmu_enabled()
			|| (!block->mmuNoLink && block->BlockType != BET_StaticIntr && mmu_canLink(block->vaddr, target))))
	{
		*p = branchTo(p, linkStub) | 0x80000000;		// bl
		return;
	}
	// the pc in w29 (movz, movk), which the main loop takes and the linked block's pc check
	p[0] = 0x52800000 | (target & 0xFFFF) << 5 | 29;
	p[1] = 0x72A00000 | (target >> 16) << 5 | 29;
	if (linked == nullptr && cpuRunning && block->exitAwaySize == DispatchExitSize)
		writeDispatch(p, target);
	else
		p[2] = branchTo(p + 2, linked != nullptr ? (const void *)linked->code : arm64_no_update);
}

static void writeExits(const RuntimeBlockInfo *block, const Sh4Context& sh4ctx)
{
	const int exits = knownExits(block);
	if (exits == 0)
		return;
	u32 *p = (u32 *)((u8 *)block->code + block->relink_offset);
	u32 *away = (u32 *)((u8 *)block->code + block->exitAway);
	if (exits == 1)
	{
		const bool toNext = block->BlockType == BET_StaticIntr;
		const u32 target = toNext ? block->NextBlock : block->BranchBlock;
		const RuntimeBlockInfo *linked = toNext ? block->pNextBlock : block->pBranchBlock;
		writeExitAway(away, block, target, linked, linkBlockGenericStub, sh4ctx.CpuRunning);
		const u32 *entry = linkedEntry(block, target, linked);
		*p = entry == p + 1 ? Nop : branchTo(p, entry != nullptr ? entry : away);
		return;
	}
	writeExitAway(away, block, block->BranchBlock, block->pBranchBlock, linkBlockBranchStub, sh4ctx.CpuRunning);
	const u32 *branch = linkedEntry(block, block->BranchBlock, block->pBranchBlock);
	u32 *awayNext = away + block->exitAwaySize;
	writeExitAway(awayNext, block, block->NextBlock, block->pNextBlock, linkBlockNextStub, sh4ctx.CpuRunning);
	const u32 *next = linkedEntry(block, block->NextBlock, block->pNextBlock);
	if (branch == nullptr)
		branch = away;
	if (next == nullptr)
		next = awayNext;
	// the one within a conditional branch's reach (1 MB) by it, then the other: nothing when it is the code right behind, as the
	// block first gone to from here is, compiled next
	auto inReach = [p](const u32 *to) { return to - p >= -(1 << 18) && to - p < (1 << 18); };
	bool onSet = block->BlockType & 1;	// taken when the condition is 1
	if (!inReach(branch) || branch == p + 2)
	{
		if (inReach(next))
		{
			std::swap(branch, next);
			onSet = !onSet;
		}
		else if (!inReach(branch))
			branch = away;
	}
	const u32 distance = ((u32)(branch - p) & 0x7FFFF) << 5;
	// the condition: the flags (exitCond), T in w18 (exitTestsT), or w29, from jcond or compileBlock
	if (block->exitCond != -1)
		p[0] = 0x54000000 | distance | (u32)(onSet ? block->exitCond : block->exitCond ^ 1);
	else
		p[0] = (onSet ? 0x35000000 : 0x34000000) | distance | (block->exitTestsT ? 18 : 29);	// cbnz, cbz
	p[1] = next == p + 2 ? Nop : branchTo(p + 1, next);
}

class Arm64Assembler : public MacroAssembler
{
	typedef void (MacroAssembler::*Arm64Op_RRO)(const Register&, const Register&, const Operand&);
	typedef void (MacroAssembler::*Arm64Op_RROF)(const Register&, const Register&, const Operand&, enum FlagsUpdate);
	typedef void (MacroAssembler::*Arm64Fop_RRR)(const VRegister&, const VRegister&, const VRegister&);

public:
	Arm64Assembler(Sh4Context& sh4ctx, Sh4CodeBuffer& codeBuffer)
	: Arm64Assembler(sh4ctx, codeBuffer, codeBuffer.get()) { }

	Arm64Assembler(Sh4Context& sh4ctx, Sh4CodeBuffer& codeBuffer, void *buffer)
	: MacroAssembler((u8 *)buffer, codeBuffer.capacity()), regalloc(this), sh4ctx(sh4ctx), codeBuffer(codeBuffer)
	{
		// Deadcast: the macro assembler's FP scratch d15, not d31 (FR15 when pinned)
		GetScratchVRegisterList()->Remove(d31);
		GetScratchVRegisterList()->Combine(d15);
		call_regs.push_back((const WRegister*)&w0);
		call_regs.push_back((const WRegister*)&w1);
		call_regs.push_back((const WRegister*)&w2);
		call_regs.push_back((const WRegister*)&w3);
		call_regs.push_back((const WRegister*)&w4);
		call_regs.push_back((const WRegister*)&w5);
		call_regs.push_back((const WRegister*)&w6);
		call_regs.push_back((const WRegister*)&w7);

		call_regs64.push_back((const XRegister*)&x0);
		call_regs64.push_back((const XRegister*)&x1);
		call_regs64.push_back((const XRegister*)&x2);
		call_regs64.push_back((const XRegister*)&x3);
		call_regs64.push_back((const XRegister*)&x4);
		call_regs64.push_back((const XRegister*)&x5);
		call_regs64.push_back((const XRegister*)&x6);
		call_regs64.push_back((const XRegister*)&x7);

		call_fregs.push_back(&s0);
		call_fregs.push_back(&s1);
		call_fregs.push_back(&s2);
		call_fregs.push_back(&s3);
		call_fregs.push_back(&s4);
		call_fregs.push_back(&s5);
		call_fregs.push_back(&s6);
		call_fregs.push_back(&s7);
	}

	void binaryOp_RRO(shil_opcode* op, Arm64Op_RRO arm_op, Arm64Op_RROF arm_op2, FlagsUpdate flags = LeaveFlags)
	{
		Operand op3 = Operand(0);
		if (op->rs2.is_imm())
		{
			// Deadcast: add and sub take it signed: a negative one is then a sub or add of its opposite (one
			// instruction), not a mov and the op
			if (arm_op2 != NULL)
				op3 = Operand((int64_t)(s32)op->rs2._imm);
			else
				op3 = Operand(op->rs2._imm);
		}
		else if (op->rs2.is_r32i())
		{
			op3 = Operand(regalloc.MapRegister(op->rs2));
		}
		if (arm_op != NULL)
			((*this).*arm_op)(regalloc.MapRegister(op->rd), regalloc.MapRegister(op->rs1), op3);
		else
			((*this).*arm_op2)(regalloc.MapRegister(op->rd), regalloc.MapRegister(op->rs1), op3, flags);
	}

	void binaryFop(shil_opcode* op, Arm64Fop_RRR arm_op)
	{
		VRegister reg1;
		VRegister reg2;
		if (op->rs1.is_imm())
		{
			loadFloat(s0, op->rs1._imm);
			reg1 = s0;
		}
		else
		{
			reg1 = regalloc.MapVRegister(op->rs1);
		}
		if (op->rs2.is_imm())
		{
			loadFloat(s5, op->rs2._imm);	// (v1-v4: matrixLoaded)
			reg2 = s5;
		}
		else
		{
			reg2 = regalloc.MapVRegister(op->rs2);
		}
		((*this).*arm_op)(regalloc.MapVRegister(op->rd), reg1, reg2);
	}

	// Deadcast: an operand's register, or its constant in the one given
	Register regOrImm(const shil_param& param, const Register& scratch)
	{
		if (!param.is_imm())
			return regalloc.MapRegister(param);
		Mov(scratch, param.imm_value());
		return scratch;
	}

	const Register& GenMemAddr(const shil_opcode& op, const Register* raddr = NULL)
	{
		const Register* ret_reg = raddr == NULL ? &w0 : raddr;

		if (op.rs3.is_imm())
		{
			// Deadcast: the offset signed (mov.l @(-8,Rn) -> sub, not mov and add)
			const int64_t offset = (s32)op.rs3._imm;
			if (regalloc.IsAllocg(op.rs1))
				Add(*ret_reg, regalloc.MapRegister(op.rs1), offset);
			else
			{
				Ldr(*ret_reg, sh4_context_mem_operand(op.rs1._reg));
				Add(*ret_reg, *ret_reg, offset);
			}
		}
		else if (op.rs3.is_r32i())
		{
			if (regalloc.IsAllocg(op.rs1) && regalloc.IsAllocg(op.rs3))
				Add(*ret_reg, regalloc.MapRegister(op.rs1), regalloc.MapRegister(op.rs3));
			else
			{
				Ldr(*ret_reg, sh4_context_mem_operand(op.rs1._reg));
				Ldr(w3, sh4_context_mem_operand(op.rs3._reg));
				Add(*ret_reg, *ret_reg, w3);
			}
		}
		else if (!op.rs3.is_null())
		{
			die("invalid rs3");
		}
		else if (op.rs1.is_reg())
		{
			if (regalloc.IsAllocg(op.rs1))
			{
				if (raddr == NULL)
					ret_reg = &regalloc.MapRegister(op.rs1);
				else
					Mov(*ret_reg, regalloc.MapRegister(op.rs1));
			}
			else
			{
				Ldr(*ret_reg, sh4_context_mem_operand(op.rs1._reg));
			}
		}
		else
		{
			verify(op.rs1.is_imm());
			Mov(*ret_reg, op.rs1._imm);
		}

		return *ret_reg;
	}

	// Deadcast: a constant in an FP register, 0 without a trip from the integer registers
	void loadFloat(const VRegister& reg, u32 bits)
	{
		if (bits == 0)
			Movi(VRegister(reg.GetCode(), 64), 0);
		else if ((bits & 0xFFFF) == 0 && !IsImmFP32(reinterpret_cast<const f32&>(bits)))
		{
			// Deadcast: 10, 100, 255...: made here, not loaded from a cache line of its own
			Mov(w16, bits);
			Fmov(reg, w16);
		}
		else
			Fmov(reg, reinterpret_cast<const f32&>(bits));
	}

	static bool isReg(const shil_param& param, Sh4RegType first, Sh4RegType last) {
		return param.is_reg() && param._reg <= last && param._reg + param.count() > first;
	}
	static bool writes(const shil_opcode& op, Sh4RegType first, Sh4RegType last) {
		return isReg(op.rd, first, last) || isReg(op.rd2, first, last);
	}

	// Deadcast: bt.s and bf.s test T before their delay slot: when that leaves T alone, the exit tests it, as for bt and bf
	void testTAtExit()
	{
		if (!pinnedRegs || !block->has_jcond)
			return;
		std::vector<shil_opcode>& ops = block->oplist;
		const auto jcond = std::find_if(ops.begin(), ops.end(), [](const shil_opcode& op) { return op.op == shop_jcond; });
		if (jcond == ops.end() || !jcond->rs1.is_reg() || jcond->rs1._reg != reg_sr_T)
			return;
		for (auto op = jcond + 1; op != ops.end(); ++op)
			if (op->op == shop_ifb || op->op == shop_sync_sr || writes(*op, reg_sr_T, reg_sr_T))
				return;
		ops.erase(jcond);
		block->has_jcond = false;
	}

	// Deadcast: whether op i, an addition or a subtraction, is followed by a comparison of its result with 0 (dt): it then
	// sets the flags, and there is no compare
	bool comparedWithZero(size_t i) const
	{
		if (i + 1 >= block->oplist.size())
			return false;
		const shil_opcode& op = block->oplist[i];
		const shil_opcode& next = block->oplist[i + 1];
		return (op.op == shop_sub || op.op == shop_add) && next.op == shop_seteq && op.rd.is_r32i() && next.rs1.is_reg()
				&& next.rs1._reg == op.rd._reg && next.rs2.is_imm() && next.rs2._imm == 0;
	}

	// Deadcast: the addresses the block's stores and prefs will have, as far as the registers now (it is compiled as it is
	// about to run) and its constants tell, else -1. Guesses: they only choose how the code is laid out.
	void guessAddresses()
	{
		guessed.assign(block->oplist.size(), -1);
		s64 known[16];
		for (int i = 0; i < 16; i++)
			known[i] = sh4ctx.r[i];
		const auto value = [&known](const shil_param& param) -> s64 {
			if (param.is_null())
				return 0;
			if (param.is_imm())
				return param._imm;
			return isReg(param, reg_r0, reg_r15) ? known[param._reg - reg_r0] : -1;
		};
		for (size_t i = 0; i < block->oplist.size(); i++)
		{
			const shil_opcode& op = block->oplist[i];
			s64 result = -1;
			if (op.op == shop_ifb || op.op == shop_sync_sr)
				std::fill(std::begin(known), std::end(known), -1);
			else if (op.op == shop_mov32)
				result = value(op.rs1);
			else if (op.op == shop_add || op.op == shop_sub || op.op == shop_writem || op.op == shop_pref)
			{
				const s64 a = value(op.rs1);
				const s64 b = value(op.op == shop_writem ? op.rs3 : op.rs2);
				if (a >= 0 && b >= 0)
					result = (u32)(op.op == shop_sub ? a - b : a + b);
				if (op.op == shop_writem || op.op == shop_pref)
					guessed[i] = result;
			}
			for (const shil_param *rd : { &op.rd, &op.rd2 })
				if (isReg(*rd, reg_r0, reg_r15))
					known[rd->_reg - reg_r0] = rd == &op.rd ? result : -1;
		}
	}
	static bool inStoreQueues(s64 address) {
		return address >= 0 && (address >> 26) == 0x38;
	}

	// Deadcast: the stores of a vertex to a store queue, in one block: from one base register, to the same 32 bytes. Their
	// address is checked once, before the first (arm64seq::queueLine), and x4 then points to the 32 bytes in sq_buffer:
	// each is one instruction, and the pref that sends them needs no check. Any other address: the same ops as ever, out
	// of line (genQueueGroupsSlow), and back.
	struct QueueGroup
	{
		size_t first = 0, last = 0;			// ops
		s32 line = 0;						// the 32 bytes' address, less the base register's value before the first
		std::map<size_t, u32> stores;		// op, offset in the 32 bytes
		std::vector<size_t> prefs;
		Label slow, after;
		std::unique_ptr<Arm64RegAlloc> before, end;	// the registers before the first op, after the last
		int matrixBefore = -1, matrixAfter = -1;
	};
	std::list<QueueGroup> queueGroups;
	QueueGroup *queueGroup = nullptr;	// the one being compiled
	std::vector<s64> guessed;			// guessAddresses
	int matrixLoaded = -1;				// Deadcast: the matrix (its offset in the context) that v1-v4 hold, else -1 (keepsMatrix)

	bool isQueueStore(const shil_opcode& op) const
	{
		return op.op == shop_writem && op.size >= 4 && isReg(op.rs1, reg_r0, reg_r15) && (op.rs3.is_null() || op.rs3.is_imm())
				&& op.rs2.is_reg() && sqStoreSites.count(block->vaddr + op.guest_offs) != 0;
	}

	// the group that starts at op first, its 32 bytes at line from the base's value there. With no line: all its stores
	// to come, wherever they are
	void scanQueueGroup(QueueGroup& group, size_t first, const s32 *line)
	{
		const Sh4RegType base = block->oplist[first].rs1._reg;
		group.first = first;
		group.line = line == nullptr ? 0 : *line;
		s32 moved = 0;	// the base, since the first op
		for (size_t i = first; i < block->oplist.size(); i++)
		{
			const shil_opcode& op = block->oplist[i];
			if (op.op == shop_ifb || op.op == shop_sync_sr || op.op == shop_sync_fpscr)
				return;
			// x4 is one of the three registers blocks allocate
			std::set<Sh4RegType> allocated;
			for (const shil_param *param : { &op.rs1, &op.rs2, &op.rs3, &op.rd, &op.rd2 })
				if (param->is_r32i() && !regalloc.IsPinned(param->_reg))
					allocated.insert(param->_reg);
			if (allocated.size() > 2)
				return;
			if (isQueueStore(op) && op.rs1._reg == base)
			{
				const s32 offset = moved + (op.rs3.is_imm() ? (s32)op.rs3._imm : 0) - group.line;
				if (line != nullptr && (offset < 0 || offset + op.size > 32 || offset % op.size != 0))
					return;
				group.stores[i] = offset;
				group.last = i;
			}
			else if (op.op == shop_pref && op.rs1.is_reg() && op.rs1._reg == base
					&& (line == nullptr || (moved >= group.line && moved < group.line + 32)))
			{
				group.prefs.push_back(i);
				group.last = i;
			}
			if (writes(op, base, base))
			{
				if ((op.op != shop_add && op.op != shop_sub) || !op.rs1.is_reg() || op.rs1._reg != base || !op.rs2.is_imm())
					return;
				moved += op.op == shop_add ? (s32)op.rs2._imm : -(s32)op.rs2._imm;
			}
		}
	}

	void findQueueGroups(bool optimise)
	{
		static_assert(offsetof(Sh4Context, sq_buffer) == 0);
		queueGroups.clear();
		if (!pinnedRegs || !windowAccesses() || sqStoreSites.empty())
			return;
		for (size_t i = 0; i < block->oplist.size(); i++)
		{
			const shil_opcode& op = block->oplist[i];
			if (!isQueueStore(op) || !compactMemAccess(op, optimise))
				continue;
			const s32 offset = op.rs3.is_imm() ? (s32)op.rs3._imm : 0;
			s32 line;
			if (inStoreQueues(guessed[i]))
				line = offset - (s32)(guessed[i] & 31);
			else
			{
				// not known now: all its stores fill 32 bytes
				QueueGroup all;
				scanQueueGroup(all, i, nullptr);
				s32 low = INT32_MAX, high = INT32_MIN;
				for (const auto& [store, at] : all.stores)
				{
					low = std::min(low, (s32)at);
					high = std::max(high, (s32)at + (s32)block->oplist[store].size);
				}
				if (high - low != 32)
					continue;
				line = low;
			}
			queueGroups.emplace_back();
			scanQueueGroup(queueGroups.back(), i, &line);
			if (queueGroups.back().stores.size() < 2)
				queueGroups.pop_back();
			else
				i = queueGroups.back().last;
		}
	}

	void beginQueueGroup(size_t i)
	{
		const auto group = std::find_if(queueGroups.begin(), queueGroups.end(), [i](const QueueGroup& g) { return g.first == i; });
		if (group == queueGroups.end())
			return;
		if (!regalloc.Reserve(W4))
		{
			queueGroups.erase(group);
			return;
		}
		queueGroup = &*group;
		queueGroup->before = std::make_unique<Arm64RegAlloc>(regalloc);
		queueGroup->matrixBefore = matrixLoaded;
		arm64seq::queueLine(*this, regalloc.MapRegister(block->oplist[i].rs1), queueGroup->line, x4, &queueGroup->slow);
	}

	void endQueueGroup(size_t i)
	{
		if (queueGroup == nullptr || queueGroup->last != i)
			return;
		Bind(&queueGroup->after);
		queueGroup->end = std::make_unique<Arm64RegAlloc>(regalloc);
		queueGroup->matrixAfter = matrixLoaded;
		queueGroup = nullptr;
		regalloc.Release(W4);
	}

	void genQueueGroupsSlow(bool optimise)
	{
		if (queueGroups.empty())
			return;
		const Arm64RegAlloc done = regalloc;
		for (QueueGroup& group : queueGroups)
		{
			Bind(&group.slow);
			regalloc = *group.before;
			matrixLoaded = group.matrixBefore;
			for (size_t i = group.first; i <= group.last; i++)
				compileOp(i, optimise);
			// back to the same registers
			verify(regalloc.SameAs(*group.end) && matrixLoaded == group.matrixAfter);
			B(&group.after);
		}
		regalloc = done;
		queueGroups.clear();
	}

	// a group's store, to x4's 32 bytes
	bool genQueueGroupStore(const shil_opcode& op, size_t i)
	{
		if (queueGroup == nullptr)
			return false;
		const auto store = queueGroup->stores.find(i);
		if (store == queueGroup->stores.end())
			return false;
		const MemOperand to(x4, store->second);
		if (op.size == 8 && regalloc.IsAllocf(op.rs2))
			Stp(regalloc.MapVRegister(op.rs2, 0), regalloc.MapVRegister(op.rs2, 1), to);
		else if (op.size == 8)
		{
			shil_param_to_host_reg(op.rs2, x1);
			Str(x1, to);
		}
		else if (regalloc.IsAllocg(op.rs2))
			Str(regalloc.MapRegister(op.rs2), to);
		else if (regalloc.IsAllocf(op.rs2))
			Str(regalloc.MapVRegister(op.rs2), to);
		else
		{
			shil_param_to_host_reg(op.rs2, w1);
			Str(w1, to);
		}
		return true;
	}

	// Deadcast: whether a pref is likely a store queue's flush, else a cache prefetch: compiled in line, or out of line
	bool likelyFlush(size_t i) const
	{
		if (guessed[i] >= 0)
			return inStoreQueues(guessed[i]);
		const shil_opcode& op = block->oplist[i];
		return std::any_of(block->oplist.begin(), block->oplist.end(), [&](const shil_opcode& store) {
			return isQueueStore(store) && op.rs1.is_reg() && store.rs1._reg == op.rs1._reg;
		});
	}
	bool prefOutOfLine(size_t i)
	{
		const shil_opcode& op = block->oplist[i];
		if (mmu_enabled() || !pinnedRegs || !isReg(op.rs1, reg_r0, reg_r15) || likelyFlush(i))
			return false;
		return std::none_of(queueGroups.begin(), queueGroups.end(), [i](const QueueGroup& group) {
			return std::find(group.prefs.begin(), group.prefs.end(), i) != group.prefs.end();
		});
	}
	struct PrefStub
	{
		Label entry, back;
		Register address;
		int matrix;
	};
	std::list<PrefStub> prefStubs;

	// Deadcast: the cache line at an SH4 address, through the window. A hint: no fault where it maps nothing
	void genPrefetch(const Register& address)
	{
		if (pinnedRegs)
			Prfm(PLDL1KEEP, MemOperand(x27, address, UXTW));
	}

	void genPrefStubs()
	{
		for (PrefStub& stub : prefStubs)
		{
			Bind(&stub.entry);
			Mov(w0, stub.address);
			GenCall(sqFlush);
			genReloadMatrix(stub.matrix);
			B(&stub.back);
		}
		prefStubs.clear();
	}

	// Deadcast: v1-v4 keep ftrv's matrix for the next one (matrixLoaded) as long as the ops between leave them and XF
	// alone. A memory access may call C, out of line, where they are then loaded again.
	void genReloadMatrix(int matrix)
	{
		if (matrix != -1)
			arm64seq::loadMatrix(*this, matrix);
	}
	bool keepsMatrix(const shil_opcode& op, size_t i)
	{
		if (matrixLoaded == -1 || writes(op, reg_xf_0, reg_xf_15))
			return false;
		switch (op.op)
		{
		case shop_mov32: case shop_mov64: case shop_jcond: case shop_jdyn: case shop_swaplb: case shop_neg: case shop_not:
		case shop_and: case shop_or: case shop_xor: case shop_add: case shop_sub: case shop_shl: case shop_shr: case shop_sar:
		case shop_ror: case shop_adc: case shop_sbc: case shop_negc: case shop_rocr: case shop_rocl: case shop_shld:
		case shop_shad: case shop_test: case shop_seteq: case shop_setge: case shop_setgt: case shop_setae: case shop_setab:
		case shop_setpeq: case shop_mul_u16: case shop_mul_s16: case shop_mul_i32: case shop_mul_u64: case shop_mul_s64:
		case shop_ext_s8: case shop_ext_s16: case shop_xtrct: case shop_fadd: case shop_fsub: case shop_fmul: case shop_fdiv:
		case shop_fabs: case shop_fneg: case shop_fsqrt: case shop_fmac: case shop_fsrra: case shop_fsetgt: case shop_fseteq:
		case shop_fsca: case shop_cvt_f2i_t: case shop_cvt_i2f_n: case shop_cvt_i2f_z:
			return true;
		case shop_fipr:
			return pinnedVector(op.rs1) && pinnedVector(op.rs2);
		case shop_readm:
		case shop_writem:
			return op.rs1.is_reg() && pinnedRegs && windowAccesses();
		case shop_pref:
			return prefOutOfLine(i);
		default:
			return false;
		}
	}

	// one op of the block
	void compileOp(size_t i, bool optimise)
	{
		shil_opcode& op  = block->oplist[i];
		if (op.op != shop_ftrv && !keepsMatrix(op, i))
			matrixLoaded = -1;
		regalloc.OpBegin(&op, i);

		switch (op.op)
		{
		case shop_ifb:	// Interpreter fallback
			if (op.rs1._imm)	// if NeedPC()
			{
				Mov(w0, op.rs2._imm);
				Str(w0, sh4_context_mem_operand(&sh4ctx.pc));
			}

			Mov(x0, x28);
			Mov(w1, op.rs3._imm);
			if (!mmu_enabled())
			{
				GenCallRuntime(OpDesc[op.rs3._imm]->oph);
			}
			else
			{
				Mov(x2, reinterpret_cast<uintptr_t>(*OpDesc[op.rs3._imm]->oph));	// op handler
				Mov(w3, block->vaddr + op.guest_offs - (op.delay_slot ? 1 : 0));	// pc

				GenCallRuntime(interpreter_fallback);
				// Deadcast: it may have written PTEH, changing the ASID and its window
				genReloadWindow();
			}

			break;

		case shop_jcond:
		case shop_jdyn:
			{
				const Register rd = regalloc.MapRegister(op.rd);
				if (op.rs2.is_imm())
					Add(rd, regalloc.MapRegister(op.rs1), op.rs2._imm);
				else
					Mov(rd, regalloc.MapRegister(op.rs1));
				// Save it for the branching at the end of the block (pinned, it is there)
				if (!rd.Is(w29))
					Mov(w29, rd);
			}
			break;

		case shop_mov32:
			verify(op.rd.is_reg());
			verify(op.rs1.is_reg() || op.rs1.is_imm());

			if (regalloc.IsAllocf(op.rd))
			{
				const VRegister rd = regalloc.MapVRegister(op.rd);
				if (op.rs1.is_imm())
					loadFloat(rd, op.rs1._imm);
				else if (regalloc.IsAllocf(op.rs1))
					Fmov(rd, regalloc.MapVRegister(op.rs1));
				else
					Fmov(rd, regalloc.MapRegister(op.rs1));
			}
			else
			{
				const Register rd = regalloc.MapRegister(op.rd);
				if (op.rs1.is_imm())
					Mov(rd, op.rs1._imm);
				else if (regalloc.IsAllocg(op.rs1))
					Mov(rd, regalloc.MapRegister(op.rs1));
				else
					Fmov(rd, regalloc.MapVRegister(op.rs1));
			}
			break;

		case shop_mov64:
			{
				verify(op.rd.is_reg());
				verify(op.rs1.is_reg() || op.rs1.is_imm());

				if (!regalloc.IsAllocf(op.rd))
				{
					verify(!regalloc.IsAllocf(op.rs1));
					shil_param_to_host_reg(op.rs1, x3);
					host_reg_to_shil_param(op.rd, x3);
				}
				else
				{
					const VRegister& rd0 = regalloc.MapVRegister(op.rd, 0);
					const VRegister& rs0 = regalloc.MapVRegister(op.rs1, 0);
					const VRegister& rd1 = regalloc.MapVRegister(op.rd, 1);
					const VRegister& rs1 = regalloc.MapVRegister(op.rs1, 1);
					if (rd0.Is(rs1))
					{
						Fmov(w0, rd0);
						Fmov(rd0, rs0);
						Fmov(rd1, w0);
					}
					else
					{
						if (!rd0.Is(rs0))
							Fmov(rd0, rs0);
						if (!rd1.Is(rs1))
							Fmov(rd1, rs1);
					}
				}
			}
			break;

		case shop_readm:
			GenReadMemory(op, i, optimise);
			break;

		case shop_writem:
			GenWriteMemory(op, i, optimise);
			break;

		case shop_sync_sr:
			if (pinnedRegs)
				GenCall(srSync);
			else
				GenCallRuntime(UpdateSR);
			break;
		case shop_sync_fpscr:
			if (pinnedRegs)
				GenCall(fpscrSync);
			else
			{
				Mov(x0, x28);
				GenCallRuntime(Sh4Context::UpdateFPSCR);
			}
			break;

		case shop_swaplb:
			{
				const Register rs1 = regalloc.MapRegister(op.rs1);
				const Register rd = regalloc.MapRegister(op.rd);
				Mov(w0, Operand(rs1, LSR, 16));
				Rev16(rd, rs1);
				Bfi(rd, w0, 16, 16);
			}
			break;

		case shop_neg:
			Neg(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1));
			break;
		case shop_not:
			Mvn(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1));
			break;

		case shop_and:
			binaryOp_RRO(&op, &MacroAssembler::And, NULL);
			break;
		case shop_or:
			binaryOp_RRO(&op, &MacroAssembler::Orr, NULL);
			break;
		case shop_xor:
			binaryOp_RRO(&op, &MacroAssembler::Eor, NULL);
			break;
		case shop_add:
			binaryOp_RRO(&op, NULL, &MacroAssembler::Add, comparedWithZero(i) ? SetFlags : LeaveFlags);
			break;
		case shop_sub:
			binaryOp_RRO(&op, NULL, &MacroAssembler::Sub, comparedWithZero(i) ? SetFlags : LeaveFlags);
			break;
		case shop_shl:
			if (op.rs2.is_imm())
				Lsl(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), op.rs2._imm);
			else if (op.rs2.is_reg())
				Lsl(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), regalloc.MapRegister(op.rs2));
			break;
		case shop_shr:
			if (op.rs2.is_imm())
				Lsr(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), op.rs2._imm);
			else if (op.rs2.is_reg())
				Lsr(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), regalloc.MapRegister(op.rs2));
			break;
		case shop_sar:
			if (op.rs2.is_imm())
				Asr(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), op.rs2._imm);
			else if (op.rs2.is_reg())
				Asr(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), regalloc.MapRegister(op.rs2));
			break;
		case shop_ror:
			if (op.rs2.is_imm())
				Ror(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), op.rs2._imm);
			else if (op.rs2.is_reg())
				Ror(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), regalloc.MapRegister(op.rs2));
			break;

		case shop_adc:
			{
				Register reg1;
				Operand op2 = Operand(0);
				Register reg3;
				if (op.rs1.is_imm())
				{
					Mov(w0, op.rs1.imm_value());
					reg1 = w0;
				}
				else
				{
					reg1 = regalloc.MapRegister(op.rs1);
				}
				if (op.rs2.is_imm())
					op2 = Operand(op.rs2.imm_value());
				else
					op2 = regalloc.MapRegister(op.rs2);
				if (op.rs3.is_imm())
				{
					Mov(w1, op.rs3.imm_value());
					reg3 = w1;
				}
				else
				{
					reg3 = regalloc.MapRegister(op.rs3);
				}
				Cmp(reg3, 1);	// C = rs3
				Adcs(regalloc.MapRegister(op.rd), reg1, op2); // (C,rd)=rs1+rs2+rs3(C)
				if (!deadCarry(op, i))
					Cset(regalloc.MapRegister(op.rd2), cs);	// rd2 = C
			}
			break;
		case shop_sbc:
			{
				Register reg1;
				Operand op2 = Operand(0);
				Operand op3 = Operand(0);
				if (op.rs1.is_imm())
				{
					Mov(w0, op.rs1.imm_value());
					reg1 = w0;
				}
				else
				{
					reg1 = regalloc.MapRegister(op.rs1);
				}
				if (op.rs2.is_imm())
					op2 = Operand(op.rs2.imm_value());
				else
					op2 = regalloc.MapRegister(op.rs2);
				if (op.rs3.is_imm())
					op3 = Operand(op.rs3.imm_value());
				else
					op3 = regalloc.MapRegister(op.rs3);
				Cmp(wzr, op3);	// C = ~rs3
				Sbcs(regalloc.MapRegister(op.rd), reg1, op2); // (C,rd) = rs1 - rs2 - ~rs3(C)
				if (!deadCarry(op, i))
					Cset(regalloc.MapRegister(op.rd2), cc);	// rd2 = ~C
			}
			break;
		case shop_negc:
			{
				Operand op1 = Operand(0);
				Operand op2 = Operand(0);
				if (op.rs1.is_imm())
					op1 = Operand(op.rs1.imm_value());
				else
					op1 = regalloc.MapRegister(op.rs1);
				if (op.rs2.is_imm())
					op2 = Operand(op.rs2.imm_value());
				else
					op2 = regalloc.MapRegister(op.rs2);
				Cmp(wzr, op2);	// C = ~rs2
				Sbcs(regalloc.MapRegister(op.rd), wzr, op1);	// (C,rd) = 0 - rs1 - ~rs2(C)
				if (!deadCarry(op, i))
					Cset(regalloc.MapRegister(op.rd2), cc);			// rd2 = ~C
			}
			break;

		case shop_rocr:
			{
				Register reg1;
				Register reg2;
				if (op.rs1.is_imm())
				{
					Mov(w1, op.rs1.imm_value());
					reg1 = w1;
				}
				else
				{
					reg1 = regalloc.MapRegister(op.rs1);
				}
				if (op.rs2.is_imm())
				{
					Mov(w2, op.rs2.imm_value());
					reg2 = w2;
				}
				else
				{
					reg2 = regalloc.MapRegister(op.rs2);
				}
				const bool carry = !deadCarry(op, i);
				if (carry)
					Ubfx(w0, reg1, 0, 1);										// w0 = rs1[0] (new C)
				const Register rd = regalloc.MapRegister(op.rd);
				Mov(rd, Operand(reg1, LSR, 1));	// rd = rs1 >> 1
				Bfi(rd, reg2, 31, 1);				// rd |= C << 31
				if (carry)
					Mov(regalloc.MapRegister(op.rd2), w0);						// rd2 = w0 (new C)
			}
			break;
		case shop_rocl:
			{
				Register reg1;
				Register reg2;
				if (op.rs1.is_imm())
				{
					Mov(w0, op.rs1.imm_value());
					reg1 = w0;
				}
				else
				{
					reg1 = regalloc.MapRegister(op.rs1);
				}
				if (op.rs2.is_imm())
				{
					Mov(w1, op.rs2.imm_value());
					reg2 = w1;
				}
				else
				{
					reg2 = regalloc.MapRegister(op.rs2);
				}
				const bool carry = !deadCarry(op, i);
				if (carry)
					Tst(reg1, 0x80000000);						// Z = ~rs1[31]
				Orr(regalloc.MapRegister(op.rd), reg2, Operand(reg1, LSL, 1)); // rd = rs1 << 1 | rs2(C)
				if (carry)
					Cset(regalloc.MapRegister(op.rd2), ne);		// rd2 = ~Z(C)
			}
			break;

		case shop_shld:
		case shop_shad:
			{
				Register reg1;
				if (op.rs1.is_imm())
				{
					Mov(w0, op.rs1.imm_value());
					reg1 = w0;
				}
				else
				{
					reg1 = regalloc.MapRegister(op.rs1);
				}
				arm64seq::shiftVar(*this, regalloc.MapRegister(op.rd), reg1, regalloc.MapRegister(op.rs2), op.op == shop_shad);
			}
			break;

		case shop_test:
		case shop_seteq:
		case shop_setge:
		case shop_setgt:
		case shop_setae:
		case shop_setab:
			{
				const Register rs1 = regalloc.MapRegister(op.rs1);
				if (op.op == shop_test)
				{
					if (op.rs2.is_imm())
						Tst(rs1, op.rs2._imm);
					else
						Tst(rs1, regalloc.MapRegister(op.rs2));
				}
				else if (i == 0 || !comparedWithZero(i - 1))
				{
					// Deadcast: signed, cmp/eq #-1 a cmn
					if (op.rs2.is_imm())
						Cmp(rs1, (int64_t)(s32)op.rs2._imm);
					else
						Cmp(rs1, regalloc.MapRegister(op.rs2));
				}

				static const Condition shop_conditions[] = { eq, eq, ge, gt, hs, hi };

				Cset(regalloc.MapRegister(op.rd), shop_conditions[op.op - shop_test]);
			}
			break;
		case shop_setpeq:
			{
				Register reg1;
				Register reg2;
				if (op.rs1.is_imm())
				{
					Mov(w0, op.rs1.imm_value());
					reg1 = w0;
				}
				else
				{
					reg1 = regalloc.MapRegister(op.rs1);
				}
				if (op.rs2.is_imm())
				{
					Mov(w1, op.rs2.imm_value());
					reg2 = w1;
				}
				else
				{
					reg2 = regalloc.MapRegister(op.rs2);
				}
				arm64seq::anyByteEqual(*this, regalloc.MapRegister(op.rd), reg1, reg2);
			}
			break;

		case shop_mul_u16:
			{
				Register reg2;
				if (op.rs2.is_imm())
				{
					Mov(w0, op.rs2.imm_value());
					reg2 = w0;
				}
				else
				{
					reg2 = regalloc.MapRegister(op.rs2);
				}
				Uxth(w1, regalloc.MapRegister(op.rs1));
				Uxth(w2, reg2);
				Mul(regalloc.MapRegister(op.rd), w1, w2);
			}
			break;
		case shop_mul_s16:
			{
				Register reg2;
				if (op.rs2.is_imm())
				{
					Mov(w0, op.rs2.imm_value());
					reg2 = w0;
				}
				else
				{
					reg2 = regalloc.MapRegister(op.rs2);
				}
				Sxth(w1, regalloc.MapRegister(op.rs1));
				Sxth(w2, reg2);
				Mul(regalloc.MapRegister(op.rd), w1, w2);
			}
			break;
		case shop_mul_i32:
			{
				Register reg2;
				if (op.rs2.is_imm())
				{
					Mov(w0, op.rs2.imm_value());
					reg2 = w0;
				}
				else
				{
					reg2 = regalloc.MapRegister(op.rs2);
				}
				Mul(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), reg2);
			}
			break;
		case shop_mul_u64:
		case shop_mul_s64:
			{
				Register reg2;
				if (op.rs2.is_imm())
				{
					Mov(w0, op.rs2.imm_value());
					reg2 = w0;
				}
				else
				{
					reg2 = regalloc.MapRegister(op.rs2);
				}
				const Register& rd_xreg = regalloc.MapRegister(op.rd).X();
				if (op.op == shop_mul_u64)
					Umull(rd_xreg, regalloc.MapRegister(op.rs1), reg2);
				else
					Smull(rd_xreg, regalloc.MapRegister(op.rs1), reg2);
				const Register& rd2_xreg = regalloc.MapRegister(op.rd2).X();
				Lsr(rd2_xreg, rd_xreg, 32);
			}
			break;

		case shop_pref:
			{
				if (prefOutOfLine(i))
				{
					// Deadcast: a cache prefetch, most likely: nothing to do, and the flush out of line
					prefStubs.emplace_back();
					PrefStub& stub = prefStubs.back();
					stub.address = regalloc.MapRegister(op.rs1);
					stub.matrix = matrixLoaded;
					Lsr(w1, stub.address, 26);
					Cmp(w1, 0x38);
					B(&stub.entry, eq);
					// Deadcast: the cache line, asked for as the SH4 would
					genPrefetch(stub.address);
					Bind(&stub.back);
					break;
				}
				Label not_sqw;
				if (op.rs1.is_imm())
					Mov(w0, op.rs1._imm);
				else if (queueGroup != nullptr
						&& std::find(queueGroup->prefs.begin(), queueGroup->prefs.end(), i) != queueGroup->prefs.end())
					// Deadcast: checked with the stores before it (QueueGroup)
					Mov(w0, regalloc.MapRegister(op.rs1));
				else
				{
					if (regalloc.IsAllocg(op.rs1))
						Lsr(w1, regalloc.MapRegister(op.rs1), 26);
					else
					{
						Ldr(w0, sh4_context_mem_operand(op.rs1._reg));
						Lsr(w1, w0, 26);
					}
					Cmp(w1, 0x38);
					B(&not_sqw, ne);
					if (regalloc.IsAllocg(op.rs1))
						Mov(w0, regalloc.MapRegister(op.rs1));
				}

				// Deadcast: (the stubs take the context from x28)
				if (sqFlushMmu == nullptr && (mmu_enabled() || !pinnedRegs))
					Mov(x1, x28);
				if (mmu_enabled())
				{
					// Deadcast: pinned, the flush's fast path first (sqFlushMmu), without a call out
					// Deadcast: written unless translating the address raises an exception, which is
					// then raised out of line, the context completed first (genPrefSlowPaths)
					prefSlowPaths.emplace_back();
					PrefSlowPath& slow = prefSlowPaths.back();
					slow.addr = op.rs1;
					if (op.rs1.is_reg() && regalloc.IsAllocg(op.rs1))
						slow.addrHost = regalloc.MapRegister(op.rs1).GetCode();
					slow.pc = block->vaddr + op.guest_offs - (op.delay_slot ? 1 : 0);
					slow.dirty = regalloc.mmuDirty;
					if (sqFlushMmu != nullptr)
						GenCall(sqFlushMmu);
					else
						GenCallRuntime(sqWriteMmuTry);
					Cbnz(w0, &slow.entry);
					Bind(&slow.back);
				}
				else if (pinnedRegs)
					GenCall(sqFlush);
				else
				{
					Ldr(x3, sh4_context_mem_operand(&sh4ctx.doSqWrite));
					Blr(x3);
				}
				Bind(&not_sqw);
				if (op.rs1.is_reg() && regalloc.IsAllocg(op.rs1) && !likelyFlush(i))
					genPrefetch(regalloc.MapRegister(op.rs1));
			}
			break;

		case shop_ext_s8:
			Sxtb(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1));
			break;
		case shop_ext_s16:
			Sxth(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1));
			break;

		case shop_xtrct:
			{
				const Register rd = regalloc.MapRegister(op.rd);
				Register rs1;
				if (op.rs1.is_imm()) {
					rs1 = w1;
					Mov(rs1, op.rs1._imm);
				}
				else
				{
					rs1 = regalloc.MapRegister(op.rs1);
				}
				Register rs2;
				if (op.rs2.is_imm()) {
					rs2 = w2;
					Mov(rs2, op.rs2._imm);
				}
				else
				{
					rs2 = regalloc.MapRegister(op.rs2);
				}
				// Deadcast: the middle of rs2:rs1, whichever registers are the same
				Extr(rd, rs2, rs1, 16);
			}
			break;

		//
		// FPU
		//

		case shop_fadd:
			binaryFop(&op, &MacroAssembler::Fadd);
			break;
		case shop_fsub:
			binaryFop(&op, &MacroAssembler::Fsub);
			break;
		case shop_fmul:
			binaryFop(&op, &MacroAssembler::Fmul);
			break;
		case shop_fdiv:
			binaryFop(&op, &MacroAssembler::Fdiv);
			break;

		case shop_fabs:
			Fabs(regalloc.MapVRegister(op.rd), regalloc.MapVRegister(op.rs1));
			break;
		case shop_fneg:
			Fneg(regalloc.MapVRegister(op.rd), regalloc.MapVRegister(op.rs1));
			break;
		case shop_fsqrt:
			Fsqrt(regalloc.MapVRegister(op.rd), regalloc.MapVRegister(op.rs1));
			break;

		case shop_fmac:
			Fmadd(regalloc.MapVRegister(op.rd), regalloc.MapVRegister(op.rs3), regalloc.MapVRegister(op.rs2), regalloc.MapVRegister(op.rs1));
			break;

		case shop_fsrra:
			Fsqrt(s0, regalloc.MapVRegister(op.rs1));
			Fmov(s5, 1.f);	// (v1-v4: matrixLoaded)
			Fdiv(regalloc.MapVRegister(op.rd), s5, s0);
			break;

		case shop_fsetgt:
		case shop_fseteq:
			Fcmp(regalloc.MapVRegister(op.rs1), regalloc.MapVRegister(op.rs2));
			Cset(regalloc.MapRegister(op.rd), op.op == shop_fsetgt ? gt : eq);
			break;

		case shop_fsca:
			genAddress(x1, &sin_table);
			if (op.rs1.is_reg())
				Add(x1, x1, Operand(regalloc.MapRegister(op.rs1), UXTH, 3));
			else
				Add(x1, x1, Operand(op.rs1.imm_value() << 3));
			if (regalloc.IsAllocf(op.rd))
			{
				Ldp(regalloc.MapVRegister(op.rd, 0), regalloc.MapVRegister(op.rd, 1), MemOperand(x1));
			}
			else
			{
				Ldr(x2, MemOperand(x1));
				Str(x2, sh4_context_mem_operand(op.rd._reg));
			}
			break;

		// Deadcast: fipr and ftrv in single precision, fused multiply-adds: the SH4 computes them with
		// errors of its own, not exactly either (the interpreter's, in double, is exact)
		case shop_fipr:
			if (pinnedVector(op.rs1) && pinnedVector(op.rs2) && regalloc.IsAllocf(op.rd))
			{
				arm64seq::innerProduct(*this, regalloc.MapVRegister(op.rd), 16 + (op.rs1._reg - reg_fr_0), 16 + (op.rs2._reg - reg_fr_0));
				break;
			}
			genLoadVector(v0, op.rs1);
			genLoadVector(v1, op.rs2);
			Fmul(v5.V4S(), v0.V4S(), v1.V4S());
			Faddp(v6.V4S(), v5.V4S(), v5.V4S());
			Faddp(s7, v6.V2S());
			host_reg_to_shil_param(op.rd, s7);
			break;

		case shop_ftrv:
			// fd[i] = sum over j of fn[j] * fm[j * 4 + i]: the lanes are the four results
			if (pinnedVector(op.rs1) && op.rd._reg == op.rs1._reg)
			{
				const int matrix = op.rs2.reg_offset();
				if (matrixLoaded != matrix)
					arm64seq::loadMatrix(*this, matrix);
				matrixLoaded = matrix;
				arm64seq::transformVector(*this, 16 + (op.rs1._reg - reg_fr_0));
				break;
			}
			matrixLoaded = -1;
			genLoadVector(v0, op.rs1);
			Add(x2, x28, op.rs2.reg_offset());
			Ld1(v1.V4S(), v2.V4S(), v3.V4S(), v4.V4S(), MemOperand(x2));
			Fmul(v5.V4S(), v1.V4S(), v0.S(), 0);
			Fmla(v5.V4S(), v2.V4S(), v0.S(), 1);
			Fmla(v5.V4S(), v3.V4S(), v0.S(), 2);
			Fmla(v5.V4S(), v4.V4S(), v0.S(), 3);
			genStoreVector(op.rd, v5);
			break;

		case shop_frswap:
			// Deadcast: pinned FR0-FR15 with the other bank, in the context
			if (pinnedRegs)
			{
				arm64seq::swapBank(*this, 16, op.rd.reg_offset());
				break;
			}
			Add(x2, x28, op.rs1.reg_offset());
			Add(x3, x28, op.rd.reg_offset());
			Ld4(v0.V2D(), v1.V2D(), v2.V2D(), v3.V2D(), MemOperand(x2));
			Ld4(v4.V2D(), v5.V2D(), v6.V2D(), v7.V2D(), MemOperand(x3));
			St4(v4.V2D(), v5.V2D(), v6.V2D(), v7.V2D(), MemOperand(x2));
			St4(v0.V2D(), v1.V2D(), v2.V2D(), v3.V2D(), MemOperand(x3));
			break;

		case shop_cvt_f2i_t:
			arm64seq::floatToInt(*this, regalloc.MapRegister(op.rd), regalloc.MapVRegister(op.rs1));
			break;

		// Deadcast: divisions here, no call to C
		case shop_div32u:
			arm64seq::divide32u(*this, regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rd2), regOrImm(op.rs1, w0),
					regOrImm(op.rs2, w1), regOrImm(op.rs3, w17));
			break;
		case shop_div32s:
			arm64seq::divide32s(*this, regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rd2), regOrImm(op.rs1, w0),
					regOrImm(op.rs2, w1), regOrImm(op.rs3, w17));
			break;
		case shop_div32p2:
			arm64seq::divideFixup(*this, regalloc.MapRegister(op.rd), regOrImm(op.rs1, w2), regOrImm(op.rs2, w3), regOrImm(op.rs3, w17));
			break;
		case shop_div1:
			arm64seq::divideStep(*this, regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rd2), regOrImm(op.rs1, w2),
					regOrImm(op.rs2, w17), regOrImm(op.rs3, w3), sh4_context_mem_operand(&sh4ctx.sr.status));
			break;

		case shop_cvt_i2f_n:
		case shop_cvt_i2f_z:
			Scvtf(regalloc.MapVRegister(op.rd), regalloc.MapRegister(op.rs1));
			break;

		default:
			shil_chf[op.op](&op);
			break;
		}
		regalloc.OpEnd(&op);
	}

	void compileBlock(RuntimeBlockInfo* block, bool force_checks, bool optimise)
	{
		//printf("REC-ARM64 compiling %08x\n", block->addr);
		jitWriteProtect(codeBuffer, false);
		this->block = block;
		block->mmuStubs.clear();
		block->mmuSites.clear();
		block->exitTestsT = false;
		block->exitCond = -1;
		// Deadcast: whether its exits keep SR.FD as its FPU check found it (no SR written, no fallback that may)
		block->keepsFpu = mmu_enabled() && block->has_fpu_op;
		for (const shil_opcode& op : block->oplist)
			if (op.op == shop_ifb || op.op == shop_sync_sr || (op.rd.is_reg() && op.rd._reg == reg_sr_status)
					|| (op.rd2.is_reg() && op.rd2._reg == reg_sr_status))
				block->keepsFpu = false;
		CheckBlock(force_checks, block);
		
		// run register allocator
		testTAtExit();
		regalloc.DoAlloc(block, pinnedRegs);
		matrixLoaded = -1;
		guessAddresses();
		findQueueGroups(optimise);

		// scheduler
		// Deadcast: the timeslice run out (the counter negative): out of line, at the block's end. With the
		// registers pinned, the counter is in w7: no load nor store
		if (pinnedRegs)
		{
			genRareBranch(w7, 31, timesliceNear, timesliceIsland);
			Bind(&cyclesRemaining);
			Sub(w7, w7, block->guest_cycles);
		}
		else
		{
			Ldr(w1, sh4_context_mem_operand(&sh4ctx.cycle_counter));
			genRareBranch(w1, 31, timesliceNear, timesliceIsland);
			Bind(&cyclesRemaining);
			Sub(w1, w1, block->guest_cycles);
			Str(w1, sh4_context_mem_operand(&sh4ctx.cycle_counter));
		}
		if (profilerCountsRuns())
		{
			// Deadcast: the profiler's count of the block's runs
			Mov(x2, reinterpret_cast<uintptr_t>(&block->runs));
			Ldr(x3, MemOperand(x2));
			Add(x3, x3, 1);
			Str(x3, MemOperand(x2));
		}
		if (deadcast::WaitLoopHook hook = deadcast::waitLoopHook(block))
		{
			// Deadcast: a known wait loop goes by without running while nothing changes (waitloops.cpp)
			Mov(w0, block->vaddr);
			GenCallRuntime(hook);
		}
		// Deadcast: the registers the block starts with, loaded at once
		regalloc.PreloadLiveIns(16, pinnedRegs ? 2 : 6, 6);

		for (size_t i = 0; i < block->oplist.size(); i++)
		{
			beginQueueGroup(i);
			compileOp(i, optimise);
			endQueueGroup(i);
		}
		if (BET_GET_CLS(block->BlockType) == BET_CLS_COND && !block->has_jcond)
		{
			// Deadcast: the condition of the exit in w29, as jcond leaves it (writeExits): T, from its
			// register if it is in one. Pinned in w18, the exit tests it there (cbz/cbnz)
			const shil_param t(reg_sr_T);
			block->exitTestsT = pinnedRegs && regalloc.IsAllocg(t) && regalloc.MapRegister(t).Is(w18);
			if (!block->exitTestsT)
			{
				if (regalloc.IsAllocg(t))
					Mov(w29, regalloc.MapRegister(t));
				else
					Ldr(w29, sh4_context_mem_operand(&sh4ctx.sr.T));
			}
			else if (!block->oplist.empty())
			{
				// Deadcast: set by the block's last op, a comparison: the exit takes its flags, which nothing changes before it
				const shil_opcode& last = block->oplist.back();
				if (last.rd.is_reg() && last.rd._reg == reg_sr_T)
					block->exitCond = compareCondition(last.op);
			}
		}
		regalloc.Cleanup();

		// Deadcast: the exit right after the body, in the same cache lines. Then, away from it, the code that rarely runs
		// (the exits not to a linked block, the accesses' stubs, the slow paths, the failed checks): the blocks' code
		// that does is next to each other, and the CPU's instruction cache holds that much more of it.
		genExit(block);
		if (timesliceNear.IsLinked())
		{
			Bind(&timesliceNear);
			B(&timesliceOver);
		}
		if (fpuDisabledNear.IsLinked())
		{
			Bind(&fpuDisabledNear);
			B(&fpuDisabled);
		}
		goToColdCode();
		genExitAway(block);
		genQueueGroupsSlow(optimise);
		genPrefStubs();
		genMmuAccessStubs();
		genPrefSlowPaths();
		genBlockChecksFailed();

		Finalize();
		jitWriteProtect(codeBuffer, true);
	}

	// Deadcast: a tbnz to code out of line, by a branch in the code buffer's islands (written by Finalize), else by near
	void genRareBranch(const Register& reg, unsigned bit, Label& near, u32 *&island)
	{
		if (u32 *word = codeBuffer.islands(1))
		{
			vixl::ExactAssemblyScope scope(this, kInstructionSize);
			const ptrdiff_t distance = word - GetCursorAddress<u32 *>();
			if (distance >= -(1 << 13))
			{
				tbnz(reg, bit, distance);
				island = word;
				return;
			}
		}
		Tbnz(reg, bit, &near);
	}

	// Deadcast: on in the chunk's other part (Sh4CodeBuffer::prepare). In the temporary buffer, right here
	void goToColdCode()
	{
		hotSize = (u32)GetBuffer()->GetCursorOffset();
		if (const u32 cold = codeBuffer.coldOffset())
		{
			verify(hotSize <= cold);
			GetBuffer()->SkipTo(cold);
		}
	}

	// Deadcast: the condition a comparison leaves T as, in the flags, else -1
	static int compareCondition(shilop op)
	{
		switch (op)
		{
		case shop_test: case shop_seteq: case shop_fseteq: return eq;
		case shop_setge: return ge;
		case shop_setgt: case shop_fsetgt: return gt;
		case shop_setae: return hs;
		case shop_setab: return hi;
		case shop_setpeq: return ne;
		default: return -1;
		}
	}

	// Deadcast: whether T, as op i leaves it, may be read: by a later op before one writes it, by an exception or a
	// C call on the way (the context then has it), or after the block (its exit, the next block)
	bool tLiveAfter(size_t i) const
	{
		for (size_t j = i + 1; j < block->oplist.size(); j++)
		{
			const shil_opcode& op = block->oplist[j];
			for (const shil_param *rs : { &op.rs1, &op.rs2, &op.rs3 })
				if (rs->is_reg() && rs->_reg <= reg_sr_T && rs->_reg + rs->count() > reg_sr_T)
					return true;
			switch (op.op)
			{
			// compiled inline, no call, no exception (compileBlock)
			case shop_jcond: case shop_jdyn: case shop_mov32: case shop_mov64: case shop_swaplb: case shop_neg:
			case shop_not: case shop_and: case shop_or: case shop_xor: case shop_add: case shop_sub: case shop_shl:
			case shop_shr: case shop_sar: case shop_ror: case shop_adc: case shop_sbc: case shop_negc: case shop_rocr:
			case shop_rocl: case shop_shld: case shop_shad: case shop_test: case shop_seteq: case shop_setge:
			case shop_setgt: case shop_setae: case shop_setab: case shop_setpeq: case shop_mul_u16: case shop_mul_s16:
			case shop_mul_i32: case shop_mul_u64: case shop_mul_s64: case shop_ext_s8: case shop_ext_s16:
			case shop_xtrct: case shop_fadd: case shop_fsub: case shop_fmul: case shop_fdiv: case shop_fabs:
			case shop_fneg: case shop_fsqrt: case shop_fmac: case shop_fsrra: case shop_fsetgt: case shop_fseteq:
			case shop_fsca: case shop_fipr: case shop_ftrv: case shop_cvt_f2i_t: case shop_cvt_i2f_n:
			case shop_cvt_i2f_z: case shop_frswap: case shop_div32u: case shop_div32s: case shop_div32p2: case shop_div1:
				break;
			default:
				return true;
			}
			for (const shil_param *rd : { &op.rd, &op.rd2 })
				if (rd->is_reg() && rd->_reg <= reg_sr_T && rd->_reg + rd->count() > reg_sr_T)
					return false;
		}
		return true;
	}
	// whether op i's rd2 (a carry out) is T, overwritten before anything reads it: not computed
	bool deadCarry(const shil_opcode& op, size_t i) const {
		return op.rd2.is_reg() && op.rd2._reg == reg_sr_T && !tLiveAfter(i);
	}

	void canonStart(const shil_opcode *op)
	{
		CC_pars.clear();
	}

	void canonParam(const shil_opcode& op, const shil_param *prm, CanonicalParamType tp)
	{
		switch (tp)
		{

		case CPT_u32:
		case CPT_ptr:
		case CPT_f32:
		case CPT_sh4ctx:
		{
			CC_PS t = { tp, prm };
			CC_pars.push_back(t);
		}
		break;

		case CPT_u64rvL:
		case CPT_u32rv:
			host_reg_to_shil_param(*prm, w0);
			break;

		case CPT_u64rvH:
			Lsr(x1, x0, 32);
			host_reg_to_shil_param(*prm, w1);
			break;

		case CPT_f32rv:
			host_reg_to_shil_param(*prm, s0);
			break;
		}
	}

	void canonCall(const shil_opcode *op, void *function)
	{
		int regused = 0;
		int fregused = 0;

		// Args are pushed in reverse order by shil_canonical
		for (int i = CC_pars.size(); i-- > 0;)
		{
			verify(fregused < (int)call_fregs.size() && regused < (int)call_regs.size());
			const shil_param& prm = *CC_pars[i].prm;
			switch (CC_pars[i].type)
			{
			// push the params
			case CPT_u32:
				shil_param_to_host_reg(prm, *call_regs[regused++]);
				break;

			case CPT_f32:
				if (prm.is_reg())
					Fmov(*call_fregs[fregused], regalloc.MapVRegister(prm));
				else if (prm.is_imm())
					Fmov(*call_fregs[fregused], reinterpret_cast<const f32&>(prm._imm));
				else
					verify(prm.is_null());
				fregused++;
				break;

			case CPT_ptr:
				verify(prm.is_reg());
				// push the ptr itself
				Mov(*call_regs64[regused++], reinterpret_cast<uintptr_t>(prm.reg_ptr(sh4ctx)));
				break;

			case CPT_sh4ctx:
				Mov(*call_regs64[regused++], reinterpret_cast<uintptr_t>(&sh4ctx));
				break;

			case CPT_u32rv:
			case CPT_u64rvL:
			case CPT_u64rvH:
			case CPT_f32rv:
				// return values are handled in canonParam()
				break;
			}
		}
		GenCallRuntime((void (*)())function);
		for (const CC_PS& ccParam : CC_pars)
		{
			const shil_param& prm = *ccParam.prm;
			if (ccParam.type == CPT_ptr && prm.count() == 2 && regalloc.IsAllocf(prm) && (op->rd._reg == prm._reg || op->rd2._reg == prm._reg))
			{
				// fsca rd param is a pointer to a 64-bit reg so reload the regs if allocated
				Ldr(regalloc.MapVRegister(prm, 0), sh4_context_mem_operand(prm._reg));
				Ldr(regalloc.MapVRegister(prm, 1), sh4_context_mem_operand((Sh4RegType)(prm._reg + 1)));
			}
		}
	}

	MemOperand sh4_context_mem_operand(void *p)
	{
		u32 offset = (u8*)p - (u8*)&sh4ctx;
		verify((offset & 3) == 0 && offset <= 16380);	// FIXME 64-bit regs need multiple of 8 up to 32760
		return MemOperand(x28, offset);
	}
	MemOperand sh4_context_mem_operand(Sh4RegType reg)
	{
		u32 offset = getRegOffset(reg);
		verify((offset & 3) == 0 && offset <= 16380);	// FIXME 64-bit regs need multiple of 8 up to 32760
		return MemOperand(x28, offset);
	}

	void GenReadMemorySlow(u32 size)
	{
		Instruction *start_instruction = GetCursorAddress<Instruction *>();

		switch (size)
		{
		case 1:
			GenCallRuntime(addrspace::read8SX32);
			break;

		case 2:
			GenCallRuntime(addrspace::read16SX32);
			break;

		case 4:
			GenCallRuntime(addrspace::read32);
			break;

		case 8:
			GenCallRuntime(addrspace::read64);
			break;

		default:
			die("1..8 bytes");
			break;
		}
		EnsureCodeSize(start_instruction, read_memory_rewrite_size);
	}

	void GenWriteMemorySlow(u32 size)
	{
		Instruction *start_instruction = GetCursorAddress<Instruction *>();

		switch (size)
		{
		case 1:
			Uxtb(w1, w1);
			GenCallRuntime(addrspace::write8);
			break;

		case 2:
			Uxth(w1, w1);
			GenCallRuntime(addrspace::write16);
			break;

		case 4:
			GenCallRuntime(addrspace::write32);
			break;

		case 8:
			GenCallRuntime(addrspace::write64);
			break;

		default:
			die("1..8 bytes");
			break;
		}
		EnsureCodeSize(start_instruction, write_memory_rewrite_size);
	}

	// Deadcast: an address: two instructions within 4 GB of the code cache, as the program's own data is (it is in it)
	void genAddress(const Register& rd, const void *p)
	{
		const intptr_t target = reinterpret_cast<intptr_t>(p);
		const intptr_t here = reinterpret_cast<intptr_t>(CC_RW2RX(GetCursorAddress<void *>()));
		if (std::abs(target - here) >= (1ll << 32) - 1024 * 1024)
		{
			Mov(rd, target);
			return;
		}
		vixl::ExactAssemblyScope scope(this, 2 * kInstructionSize);
		const intptr_t pc = reinterpret_cast<intptr_t>(CC_RW2RX(GetCursorAddress<void *>()));
		adrp(rd, (target >> 12) - (pc >> 12));
		add(rd, rd, target & 0xfff);
	}

	void Mov_2ops(const Register& rd, uint64_t imm)
	{
		int ops = MoveImmediateHelper(this, rd, imm);
		verify(ops == 1 || ops == 2);
		if (ops == 1)
			Nop();
	}

	// Deadcast: the block's exit, at its end. To known addresses: room for writeExits
	void genExit(RuntimeBlockInfo *block)
	{
		if (block->BlockType == BET_StaticIntr || block->BlockType == BET_DynamicIntr)
		{
			// Deadcast: SR written: an interrupt pending taken, out of line; seldom any
			Ldr(w0, sh4_context_mem_operand(&sh4ctx.interrupt_pend));
			Cbnz(w0, &interruptPending);
		}
		block->relink_offset = (u32)GetBuffer()->GetCursorOffset();
		block->relink_data = 0;
		if (const int exits = knownExits(block))
		{
			block->relink_offset = reserveCode(exits);
			return;
		}
		verify(BET_GET_CLS(block->BlockType) == BET_CLS_Dynamic);
		// next_pc = *jdyn;
		// Deadcast: in w29 only: no_update stores it when stopping, and whatever needs it is given it
		if (!sh4ctx.CpuRunning)
			GenBranch(arm64_no_update);
		else if (!mmu_enabled())
		{
			genBlockTableLoad(w29);
			Br(x0);
		}
		else
		{
			// Deadcast: the main loop's lookup in mmuDispatchCache, right here: the branch to the next
			// block then is this exit's own, which the CPU predicts by itself
			genDispatchLookup(&dynamicExitSlow);
			Br(x0);
		}
	}

	// Deadcast: room for writeExits, and where. The macro assembler may put its constants anywhere but there
	u32 reserveCode(int instructions)
	{
		vixl::ExactAssemblyScope scope(this, instructions * kInstructionSize);
		const u32 offset = (u32)GetBuffer()->GetCursorOffset();
		for (int i = 0; i < instructions; i++)
			nop();
		return offset;
	}

	// Deadcast: the exit's part out of line
	void genExitAway(RuntimeBlockInfo *block)
	{
		block->exitAwaySize = mmu_enabled() && mmuwin::current != nullptr ? DispatchExitSize : ExitAwaySize;
		block->exitAway = reserveCode(knownExits(block) * block->exitAwaySize);
		if (dynamicExitSlow.IsLinked())
		{
			Bind(&dynamicExitSlow);
			GenBranch(arm64_no_update);
		}
		if (interruptPending.IsLinked())
		{
			Bind(&interruptPending);
			if (block->BlockType == BET_StaticIntr)
				Mov(w29, block->NextBlock);
			// else next_pc = *jdyn (already in w29)
			Str(w29, sh4_context_mem_operand(&sh4ctx.pc));
			GenCallRuntime(UpdateINTC);
			Ldr(w29, sh4_context_mem_operand(&sh4ctx.pc));
			GenBranch(arm64_no_update);
		}
	}

	// Deadcast: x0: the block table's code for the pc in reg: by its bits 1-24 (FPCB_BITS), counted back from the
	// table's end, where the context is. w1 scratch
	void genBlockTableLoad(const Register& reg)
	{
		static_assert(offsetof(Sh4RCB, cntx) == offsetof(Sh4RCB, fpcb) + sizeof(Sh4RCB::fpcb));
		Lsr(w1, reg, 1);
		Orr(w1, w1, ~(u32)FPCB_MASK);
		Ldr(x0, MemOperand(x28, w1, SXTW, 3));
	}

	void Finalize(bool rewrite = false)
	{
		FinalizeCode();
		u8 *start = GetBuffer()->GetStartAddress<u8 *>();
		const u32 end = (u32)GetBuffer()->GetCursorOffset();
		if (rewrite)
		{
			flushCode(start, start + end);
			return;
		}
		// Deadcast: both parts (goToColdCode), one after the other in the temporary buffer
		const u32 cold = codeBuffer.coldOffset();
		block->code = GetBuffer()->GetStartAddress<DynarecCodeEntryPtr>();
		block->host_code_size = cold == 0 ? end : hotSize;
		block->coldOffset = cold;
		block->coldSize = cold == 0 ? 0 : end - cold;
		block->host_opcodes = (block->host_code_size + block->coldSize) / kInstructionSize;
		writeExits(block, sh4ctx);
		for (auto [island, label] : { std::pair(timesliceIsland, &timesliceOver), std::pair(fpuIsland, &fpuDisabled) })
			if (island != nullptr)
			{
				*island = branchTo(island, start + label->GetLocation());
				flushCode(island, island + 1);
			}
		flushCode(start, start + block->host_code_size);
		if (block->coldSize != 0)
			flushCode(start + cold, start + end);
		codeBuffer.advance(block->host_code_size, block->coldSize);
	}

	void GenMainloop()
	{
		Label no_update;
		Label intc_sched;
		Label end_mainloop;

		pinnedRegs = mmu_enabled() ? mmuwin::current != nullptr : addrspace::window != nullptr;
		std::list<PendingThunk> thunks;
		Label callThunkLabel;
		Label lightThunkLabel;
		Label sqFlushLabel;
		Label sqFlushMmuLabel;
		Label srSyncLabel;
		Label fpscrSyncLabel;
		if (pinnedRegs)
		{
			for (uintptr_t f : { reinterpret_cast<uintptr_t>(addrspace::read8SX32), reinterpret_cast<uintptr_t>(addrspace::read16SX32),
					reinterpret_cast<uintptr_t>(addrspace::read32), reinterpret_cast<uintptr_t>(addrspace::read64),
					reinterpret_cast<uintptr_t>(addrspace::write8), reinterpret_cast<uintptr_t>(addrspace::write16),
					reinterpret_cast<uintptr_t>(addrspace::write32), reinterpret_cast<uintptr_t>(addrspace::write64),
					// the store queue's flush under the MMU: no exception (it returns 1 instead), no SH4 register read
					reinterpret_cast<uintptr_t>(sqWriteMmuTry) })
			{
				thunks.emplace_back();
				thunks.back().function = f;
			}
			pendingThunks = &thunks;
			pendingCallThunk = &callThunkLabel;
		}

		// Not yet compiled block stub
		verify(GetCursorAddress<void *>() == codeBuffer.getBase());
		// WARNING: this function must be at a fixed address, or transitioning to mmu will fail (switch)
		rdv_SetFailedToFindBlockHandler((void (*)())CC_RW2RX(GetCursorAddress<uintptr_t>()));
		// Deadcast: the pc in w29 (no exit stores it), in both modes; w29 then the pc the code is for (an
		// exception raised compiling changes it)
		Mov(w0, w29);
		GenCallRuntime(rdv_FailedToFindBlock);
		Ldr(w29, sh4_context_mem_operand(&sh4ctx.pc));
		Br(x0);

		//
		// void mainloop(void *context)
		//
		mainloop = (void (*)(void *))CC_RW2RX(GetCursorAddress<uintptr_t>());
		// For stack unwinding purposes, we pretend that the entire code block is just one function, with the same
		// unwinding instructions everywhere. This isn't true until the end of the following prolog, but exceptions
		// can only be thrown by called functions so this is good enough.
		unwinder.start(codeBuffer.getBase());

		// Save registers
		Stp(x19, x20, MemOperand(sp, -160, PreIndex));
		unwinder.allocStack(0, 160);
		unwinder.saveReg(0, x19, 160);
		unwinder.saveReg(0, x20, 152);
		Stp(x21, x22, MemOperand(sp, 16));
		unwinder.saveReg(0, x21, 144);
		unwinder.saveReg(0, x22, 136);
		Stp(x23, x24, MemOperand(sp, 32));
		unwinder.saveReg(0, x23, 128);
		unwinder.saveReg(0, x24, 120);
		Stp(x25, x26, MemOperand(sp, 48));
		unwinder.saveReg(0, x25, 112);
		unwinder.saveReg(0, x26, 104);
		Stp(x27, x28, MemOperand(sp, 64));
		unwinder.saveReg(0, x27, 96);
		unwinder.saveReg(0, x28, 88);
		Stp(d14, d15, MemOperand(sp, 80));
		unwinder.saveReg(0, d14, 80);
		unwinder.saveReg(0, d15, 72);
		Stp(d8, d9, MemOperand(sp, 96));
		unwinder.saveReg(0, d8, 64);
		unwinder.saveReg(0, d9, 56);
		Stp(d10, d11, MemOperand(sp, 112));
		unwinder.saveReg(0, d10, 48);
		unwinder.saveReg(0, d11, 40);
		Stp(d12, d13, MemOperand(sp, 128));
		unwinder.saveReg(0, d12, 32);
		unwinder.saveReg(0, d13, 24);
		Stp(x29, x30, MemOperand(sp, 144));
		unwinder.saveReg(0, x29, 16);
		unwinder.saveReg(0, x30, 8);

		Sub(x0, x0, sizeof(Sh4Context));
		Label reenterLabel;
		if (mmu_enabled())
		{
			// Push context
			Stp(x0, x1, MemOperand(sp, -16, PreIndex));
			unwinder.allocStack(0, 16);

			Ldr(x0, reinterpret_cast<uintptr_t>(&jmp_stack));
			Mov(x1, sp);
			Str(x1, MemOperand(x0));

			Bind(&reenterLabel);
			Ldr(x28, MemOperand(sp));	// Set context
			// Deadcast: the current ASID's window (deadcast/mmuwindows.h)
			Mov(x27, reinterpret_cast<uintptr_t>(&mmuwin::current));
			Ldr(x27, MemOperand(x27));
			// and the pinned registers: at the start, or as the exception just raised left them
			if (pinnedRegs)
				genPinnedLoad();
		}
		else
		{
			// Use x28 as sh4 context pointer
			Mov(x28, x0);
			// Deadcast: and x27 as the base of the dynarec's window (addrspace.h), else of the memory map,
			// right after the context (compact accesses)
			if (addrspace::window != nullptr)
				Mov(x27, reinterpret_cast<uintptr_t>(addrspace::window));
			else
				Add(x27, x28, sizeof(Sh4Context));
			if (pinnedRegs)
				genPinnedLoad();
		}
		Label do_interrupts;

		// w29 is next_pc
		Ldr(w29, MemOperand(x28, offsetof(Sh4Context, pc)));

		//
		// void arm64_no_update()
		//
		Bind(&no_update);				// next_pc _MUST_ be on w29

		Ldr(w0, MemOperand(x28, offsetof(Sh4Context, CpuRunning)));
		// Deadcast: the exits leave the pc in w29 alone (no store): the context gets it here when stopping
		Label stopAtPc;
		Cbz(w0, &stopAtPc);
		if (!mmu_enabled())
		{
			genBlockTableLoad(w29);
			Br(x0);
		}
		else
		{
			// Deadcast: pcs are looked up inline in the dispatch cache (genDispatchEntry): user space and P1/P2
			// alike. Not there, through the block table: P1/P2 by their own address, user space through the
			// code page table; then cached. Odd pcs, P3/P4 and uncached pages take bm_GetCodeByVAddr.
			Label notCached, notInLut, keep, untranslated, blockTable;
			genDispatchLookup(&notCached);
			Br(x0);

			Bind(&notCached);	// x2: the entry for this pc
			Tbnz(w29, 0, &notInLut);
			And(w1, w29, 0xC0000000);
			Cmp(w1, 0x80000000);
			B(&untranslated, eq);
			Tbnz(w29, 31, &notInLut);	// P3, P4
			Lsr(w1, w29, 12);
			if (mmuwin::current != nullptr)
			{
				// slot 0 in the window's own table (deadcast/mmuwindows.h), the rest in mmuAddressLUT
				Label global, lookUp;
				Cmp(w1, MmuSlot0Pages);
				B(&global, hs);
				Sub(x3, x27, mmuwin::CodeLutOffset);
				B(&lookUp);
				Bind(&global);
				Mov(x3, reinterpret_cast<uintptr_t>(mmuAddressLUT));
				Bind(&lookUp);
			}
			else
				Mov(x3, reinterpret_cast<uintptr_t>(mmuAddressLUT));
			Ldr(x1, MemOperand(x3, x1, LSL, 3));
			Cbz(x1, &notInLut);
			// the physical address: the host address less the memory map's base
			Add(x1, x1, Operand(w29, UXTW));
			Mov(x3, reinterpret_cast<uintptr_t>(addrspace::ram_base));
			Sub(x1, x1, x3);
			B(&blockTable);
			// P1 and P2 pcs, untranslated: the block table by the pc itself, as without the MMU
			Bind(&untranslated);
			Mov(w1, w29);
			Bind(&blockTable);
			genBlockTableLoad(w1);
			// a block not compiled yet is not kept: its code is about to change
			Mov(x3, reinterpret_cast<uintptr_t>(ngen_FailedToFindBlock));
			Cmp(x0, x3);
			B(&keep, eq);
			Str(w29, MemOperand(x2));
			Str(x0, MemOperand(x2, offsetof(MmuDispatchEntry, code)));
			// Deadcast: noted, for a flush to empty this one only (mmuDispatchCacheFlush)
			{
				Label full;
				if (mmuwin::current != nullptr)
					Sub(x3, x27, mmuwin::DispatchFilledOffset);
				else
					Mov(x3, reinterpret_cast<uintptr_t>(&mmuDispatchFilled));
				Ldr(w1, MemOperand(x3, offsetof(MmuFilled, count)));
				Cmp(w1, MmuFilled::Max);
				B(&full, hs);
				genDispatchIndex(w4);
				Add(x5, x3, offsetof(MmuFilled, index));
				Str(w4, MemOperand(x5, x1, LSL, 2));
				Bind(&full);
				Add(w1, w1, 1);
				Str(w1, MemOperand(x3, offsetof(MmuFilled, count)));
			}
			Bind(&keep);
			Br(x0);

			// the context's pc set for it, and w29 its pc after (an exception raised there changes it)
			Bind(&notInLut);
			Str(w29, sh4_context_mem_operand(&sh4ctx.pc));
			Mov(w0, w29);
			GenCallRuntime(bm_GetCodeByVAddr);
			Ldr(w29, sh4_context_mem_operand(&sh4ctx.pc));
			Br(x0);
		}

		Bind(&stopAtPc);
		Str(w29, sh4_context_mem_operand(&sh4ctx.pc));
		Bind(&end_mainloop);
		if (pinnedRegs)
			genPinnedStore();
		if (mmu_enabled())
			// Pop context
			Add(sp, sp, 16);
		// Restore registers
		Ldp(x29, x30, MemOperand(sp, 144));
		Ldp(d12, d13, MemOperand(sp, 128));
		Ldp(d10, d11, MemOperand(sp, 112));
		Ldp(d8, d9, MemOperand(sp, 96));
		Ldp(d14, d15, MemOperand(sp, 80));
		Ldp(x27, x28, MemOperand(sp, 64));
		Ldp(x25, x26, MemOperand(sp, 48));
		Ldp(x23, x24, MemOperand(sp, 32));
		Ldp(x21, x22, MemOperand(sp, 16));
		Ldp(x19, x20, MemOperand(sp, 160, PostIndex));
		Ret();

		//
		// int arm64_intc_sched(u32 pc, u32 cycle_counter)
		//
		// Deadcast: with the registers pinned the counter is w7 (the thunks keep the context's in step with it), there
		// and back; else w1, back in w0. The context gets the pc where it is read: stopping, or an event due.
		// UpdateSystem_INTC's common case right here, no call: the timeslice taken off sh4_sched_next, no
		// event due and no interrupt pending
		const Register counter = pinnedRegs ? w7 : w1;
		Label due, stopped;
		Bind(&intc_sched);
		// Add timeslice to cycle counter
		Add(counter, counter, SH4_TIMESLICE);
		if (!pinnedRegs)
			Str(counter, sh4_context_mem_operand(&sh4ctx.cycle_counter));
		Ldr(w16, sh4_context_mem_operand(&sh4ctx.CpuRunning));
		Cbz(w16, &stopped);
		// both at once: sh4_sched_next, interrupt_pend above it
		static_assert(offsetof(Sh4Context, interrupt_pend) == offsetof(Sh4Context, sh4_sched_next) + 4
				&& offsetof(Sh4Context, sh4_sched_next) % 8 == 0);
		Ldr(x2, sh4_context_mem_operand(&sh4ctx.sh4_sched_next));
		Subs(w3, w2, SH4_TIMESLICE);
		Lsr(x2, x2, 32);
		Str(w3, sh4_context_mem_operand(&sh4ctx.sh4_sched_next));
		B(&due, mi);
		Cbnz(w2, &due);
		if (!pinnedRegs)
			Mov(w0, counter);
		Ret();
		Bind(&stopped);
		Str(w0, sh4_context_mem_operand(&sh4ctx.pc));
		B(&end_mainloop);
		Bind(&due);
		Str(w0, sh4_context_mem_operand(&sh4ctx.pc));
		Mov(x29, lr);				// Save link register in case we return
		GenCallRuntime(UpdateSystem_INTC_due);
		Cbnz(w0, &do_interrupts);
		Mov(lr, x29);
		if (!pinnedRegs)
			Ldr(w0, sh4_context_mem_operand(&sh4ctx.cycle_counter));
		Ret();

		Bind(&do_interrupts);
		Ldr(w29, sh4_context_mem_operand(&sh4ctx.pc));
		B(&no_update);

		//
		// Exception handler
		//
		Label handleExceptionLabel;
		Bind(&handleExceptionLabel);
		if (mmu_enabled())
		{
			Ldr(x0, reinterpret_cast<uintptr_t>(&jmp_stack));
			Ldr(x1, MemOperand(x0));
			Mov(sp, x1);
			B(&reenterLabel);
		}

		// MMU Block check: SR.FD == 1 (FPU enabled)
		// w0: vaddr
		checkBlockFpu = GetCursorAddress<DynaCode *>();
		Label fpu_enabled;
		Ldr(w3, sh4_context_mem_operand(&sh4ctx.sr.status));
		Tbz(w3, 15, &fpu_enabled);			// test SR.FD bit

		Mov(w1, Sh4Ex_FpuDisabled);	// exception code
		GenCallRuntime(Do_Exception);
		Ldr(w29, sh4_context_mem_operand(&sh4ctx.pc));
		B(&no_update);
		Bind(&fpu_enabled);
		Ret();

		// MMU Block check: pc == vaddr
		// w0: vaddr, w1: addr
		checkBlockAddr = GetCursorAddress<DynaCode *>();
		Ldr(w2, sh4_context_mem_operand(&sh4ctx.pc));
		Cmp(w2, w0);
		Mov(w0, w1);
		Label blockCheckFailLabel;
		B(&blockCheckFailLabel, ne);
		Ret();

		// Block check fail
		// w0: addr
		Bind(&blockCheckFailLabel);
		GenCallRuntime(rdv_BlockCheckFail);
		if (mmu_enabled())
		{
			Label jumpblockLabel;
			Cbnz(x0, &jumpblockLabel);
			Ldr(w0, sh4_context_mem_operand(&sh4ctx.pc));
			GenCallRuntime(bm_GetCodeByVAddr);
			Bind(&jumpblockLabel);
		}
		// Deadcast: the code is for the context's pc, which entering it checks in w29
		Ldr(w29, sh4_context_mem_operand(&sh4ctx.pc));
		Br(x0);

		// Block linking stubs
		linkBlockBranchStub = GetCursorAddress<DynaCode *>();
		Label linkBlockShared;
		Mov(w1, 1);
		B(&linkBlockShared);

		linkBlockNextStub = GetCursorAddress<DynaCode *>();
		Mov(w1, 0);
		B(&linkBlockShared);

		linkBlockGenericStub = GetCursorAddress<DynaCode *>();
		Mov(w1, w29);	// djump/pc -> in case we need it ..

		Bind(&linkBlockShared);
		Sub(x0, lr, 4);	// go before the call
		GenCallRuntime(rdv_LinkBlock);	// returns an RX addr
		// Deadcast: for the context's pc (rdv_LinkBlock sets it), which entering the code checks in w29
		Ldr(w29, sh4_context_mem_operand(&sh4ctx.pc));
		Br(x0);

		// Store Queue write handlers
		Label writeStoreQueue32Label;
		Bind(&writeStoreQueue32Label);
		Lsr(x2, x0, 26);
		Cmp(x2, 0x38);
		GenBranchRuntime(addrspace::write32, Condition::ne);
		And(x0, x0, 0x3f);
		Str(w1, MemOperand(x28, x0));
		Ret();

		Label writeStoreQueue64Label;
		Bind(&writeStoreQueue64Label);
		Lsr(x2, x0, 26);
		Cmp(x2, 0x38);
		GenBranchRuntime(addrspace::write64, Condition::ne);
		And(x0, x0, 0x3f);
		Str(x1, MemOperand(x28, x0));
		Ret();

		if (pinnedRegs)
		{
			// Deadcast: a store queue's flush, w0 the address (pref, in the store queues' area). To the
			// TA's polygon FIFO (sqTaRegionsUpdate), as ta_vtx_data32 does: the 32 bytes copied to the
			// TA's data, a step of its state machine, its handler called only for a transition to
			// handle. Anything else, or the TA's data full, through the handler.
			// a transition to handle, to handle (w3); without a context or full, to slow
			auto genTaFifo = [this](Label& slow, Label& handle) {
				static_assert(offsetof(TaFeed, tad) == offsetof(TaFeed, limit) + 8 && offsetof(tad_context, thd_data) == 0);
				genAddress(x2, taFeed.fsm);
				arm64seq::feedTa(*this, (int)offsetof(TaFeed, limit) - (int)offsetof(TaFeed, fsm), 2048, &slow, &handle);
			};
			Bind(&sqFlushLabel);
			{
				Label slow, handle, ram;
				Ubfx(w1, w0, 20, 6);
				Add(x2, x28, SqTaRegionsOffset);
				Ldrb(w2, MemOperand(x2, x1));
				Cbz(w2, &ram);
				genTaFifo(slow, handle);
				Ret();
				Bind(&handle);
				// tail calls, through the light thunk
				Mov(w0, w3);
				Mov(x16, reinterpret_cast<uintptr_t>(ta_vtx_handle));
				B(&lightThunkLabel);
				// Deadcast: a store queue area remapped to main RAM (sqRamRegions): the 32 bytes straight there
				Bind(&ram);
				genAddress(x2, sqRamRegions);
				Ldr(x2, MemOperand(x2, x1, LSL, 3));
				Cbz(x2, &slow);
				And(w3, w0, 0xFFFE0);
				Add(x2, x2, x3);
				Ubfx(w1, w0, 5, 1);
				Add(x1, x28, Operand(x1, LSL, 5));
				Ldp(q0, q1, MemOperand(x1));
				Stp(q0, q1, MemOperand(x2));
				Ret();
				Bind(&slow);
				Mov(x1, x28);
				Ldr(x16, sh4_context_mem_operand(&sh4ctx.doSqWrite));
				B(&lightThunkLabel);
			}
			if (mmu_enabled())
			{
				Bind(&sqFlushMmuLabel);
				Label slow, handle;
				// the physical address, as sqWriteMmuTry: from the ASID's last store queue page
				genAddress(x2, &CCN_PTEH);
				Ldrb(w1, MemOperand(x2));
				genAddress(x2, sqPages);
				Add(x2, x2, Operand(x1, LSL, 3));
				static_assert(sizeof(SqPage) == 8 && offsetof(SqPage, vpage) == 0 && offsetof(SqPage, ppage) == 4);
				Ldp(w1, w3, MemOperand(x2));
				And(w16, w0, ~0xfffu);
				Cmp(w16, w1);
				B(&slow, ne);
				And(w16, w0, 0xfe0);
				Orr(w3, w3, w16);
				// area 4, below the YUV converter: the TA's polygon FIFO
				Label notTa;
				Ubfx(w1, w3, 26, 3);
				Cmp(w1, 4);
				B(&notTa, ne);
				And(w1, w3, 0x01FFFFE0);
				Cmp(w1, 0x800000);
				B(&slow, hs);
				genTaFifo(slow, handle);
				Mov(w0, wzr);
				Ret();
				// Deadcast: area 3, main RAM (WriteMemBlock_nommu_sq's): the 32 bytes through the memory map, where a
				// store to protected code faults as any other (bm_RamWriteAccess)
				Bind(&notTa);
				Cmp(w1, 3);
				B(&slow, ne);
				And(w3, w3, RAM_MASK & ~31u);
				Mov(x2, reinterpret_cast<uintptr_t>(addrspace::ram_base + 0x0C000000));
				Add(x2, x2, x3);
				Ubfx(w1, w0, 5, 1);
				Add(x1, x28, Operand(x1, LSL, 5));
				Ldp(q0, q1, MemOperand(x1));
				Stp(q0, q1, MemOperand(x2));
				Mov(w0, wzr);
				Ret();
				Bind(&handle);
				// the transition handled (ta_vtx_handle returns nothing), then 0
				Str(x30, MemOperand(sp, -16, PreIndex));
				Mov(w0, w3);
				Mov(x16, reinterpret_cast<uintptr_t>(ta_vtx_handle));
				Bl(&lightThunkLabel);
				Ldr(x30, MemOperand(sp, 16, PostIndex));
				Mov(w0, wzr);
				Ret();
				Bind(&slow);
				// sqWriteMmuTry(dest, ctx), its result returned
				Mov(x1, x28);
				Mov(x16, reinterpret_cast<uintptr_t>(sqWriteMmuTry));
				B(&lightThunkLabel);
			}

			// Deadcast: SR and FPSCR as just written, in C only for a change of register bank, or of rounding
			const auto offset = [this](const void *p) { return (int)((const u8 *)p - (const u8 *)&sh4ctx); };
			const arm64seq::StatusOffsets offsets { offset(&sh4ctx.sr.status), offset(&sh4ctx.old_sr.status), offset(&sh4ctx.fpscr),
					offset(&sh4ctx.old_fpscr), offset(&sh4ctx.interrupt_pend) };
			Bind(&srSyncLabel);
			{
				static_assert(offsetof(InterruptState, pend) == 64 && offsetof(InterruptState, enabled) == 68
						&& offsetof(InterruptState, srMask) == 72);
				Label slow;
				genAddress(x1, &interruptState);
				arm64seq::syncSr(*this, offsets, &slow);
				Ret();
				Bind(&slow);
				Mov(x16, reinterpret_cast<uintptr_t>(UpdateSR));
				B(&callThunkLabel);
			}
			Bind(&fpscrSyncLabel);
			{
				Label slow, swap;
				arm64seq::syncFpscr(*this, offsets, &slow, &swap);
				Ret();
				Bind(&swap);
				arm64seq::swapBank(*this, 16, offsetof(Sh4Context, xf));
				Ret();
				Bind(&slow);
				Mov(x0, x28);
				Mov(x16, reinterpret_cast<uintptr_t>(Sh4Context::UpdateFPSCR));
				B(&callThunkLabel);
			}

			pendingThunks = nullptr;
			pendingCallThunk = nullptr;
			Bind(&callThunkLabel);
			genThunk(0);
			Bind(&lightThunkLabel);
			genLightThunk(0);
			for (PendingThunk& thunk : thunks)
			{
				Bind(&thunk.label);
				genLightThunk(thunk.function);
			}
		}

		FinalizeCode();
		codeBuffer.advance(GetBuffer()->GetSizeInBytes());

		size_t unwindSize = unwinder.end(codeBuffer.getSize() - 128, (ptrdiff_t)CC_RW2RX(0));
		verify(unwindSize <= 128);

		arm64_no_update = GetLabelAddress<DynaCode *>(&no_update);
		arm64_intc_sched = GetLabelAddress<DynaCode *>(&intc_sched);
		handleException = (void (*)())CC_RW2RX(GetLabelAddress<uintptr_t>(&handleExceptionLabel));
		blockCheckFail = GetLabelAddress<DynaCode *>(&blockCheckFailLabel);
		writeStoreQueue32 = GetLabelAddress<DynaCode *>(&writeStoreQueue32Label);
		writeStoreQueue64 = GetLabelAddress<DynaCode *>(&writeStoreQueue64Label);
		callThunks.clear();
		callThunk = nullptr;
		lightThunk = nullptr;
		sqFlush = nullptr;
		sqFlushMmu = nullptr;
		srSync = nullptr;
		fpscrSync = nullptr;
		if (pinnedRegs)
		{
			srSync = GetLabelAddress<DynaCode *>(&srSyncLabel);
			fpscrSync = GetLabelAddress<DynaCode *>(&fpscrSyncLabel);
			callThunk = GetLabelAddress<DynaCode *>(&callThunkLabel);
			lightThunk = GetLabelAddress<DynaCode *>(&lightThunkLabel);
			sqFlush = GetLabelAddress<DynaCode *>(&sqFlushLabel);
			if (mmu_enabled())
				sqFlushMmu = GetLabelAddress<DynaCode *>(&sqFlushMmuLabel);
			for (PendingThunk& thunk : thunks)
				callThunks.emplace_back(thunk.function, GetLabelAddress<DynaCode *>(&thunk.label));
		}

		// Flush and invalidate caches
		virtmem::flush_cache(
			CC_RW2RX(GetBuffer()->GetStartAddress<void*>()), CC_RW2RX(GetBuffer()->GetEndAddress<void*>()),
			GetBuffer()->GetStartAddress<void*>(), GetBuffer()->GetEndAddress<void*>());
	}

	// Deadcast: what a faulting direct access becomes (Arm64Dynarec::rewrite): a handler call with the
	// address in w0 and data in w1, a read's result moved to the load's register. It replaces the
	// compact access's instructions (compact_read_size, compact_write_size).
	void GenMemoryRewrite(bool read, u32 size, bool fp, u32 addrReg, u32 dataReg, bool storeQueue)
	{
		Instruction *start_instruction = GetCursorAddress<Instruction *>();
		if (read)
		{
			if (addrReg != 0)
				Mov(w0, Register(addrReg, 32));
			switch (size)
			{
			case 1:
				GenCallRuntime(addrspace::read8SX32);
				break;
			case 2:
				GenCallRuntime(addrspace::read16SX32);
				break;
			case 4:
				GenCallRuntime(addrspace::read32);
				break;
			default:
				GenCallRuntime(addrspace::read64);
				break;
			}
			if (fp)
				Fmov(VRegister(dataReg, 32), w0);
			else if (dataReg != 0)
				Mov(Register(dataReg, 32), w0);
			verify(GetCursorAddress<Instruction *>() - start_instruction <= compact_read_size * kInstructionSize);
			EnsureCodeSize(start_instruction, compact_read_size);
		}
		else
		{
			// the data is never in w0 nor the address in w1 (GenWriteMemory): no move clobbers the other
			verify(addrReg != 1 && (fp || dataReg != 0));
			if (fp)
				Fmov(w1, VRegister(dataReg, 32));
			else if (dataReg != 1)
				Mov(w1, Register(dataReg, 32));
			if (addrReg != 0)
				Mov(w0, Register(addrReg, 32));
			if (storeQueue && size >= 4)
				GenCall(size == 4 ? writeStoreQueue32 : writeStoreQueue64);
			else
			{
				switch (size)
				{
				case 1:
					Uxtb(w1, w1);
					GenCallRuntime(addrspace::write8);
					break;
				case 2:
					Uxth(w1, w1);
					GenCallRuntime(addrspace::write16);
					break;
				case 4:
					GenCallRuntime(addrspace::write32);
					break;
				default:
					GenCallRuntime(addrspace::write64);
					break;
				}
			}
			verify(GetCursorAddress<Instruction *>() - start_instruction <= compact_write_size * kInstructionSize);
			EnsureCodeSize(start_instruction, compact_write_size);
		}
	}

	void GenWriteStoreQueue(u32 size)
	{
		Instruction *start_instruction = GetCursorAddress<Instruction *>();

		if (size == 4)
			GenCall(writeStoreQueue32);
		else
			GenCall(writeStoreQueue64);
		EnsureCodeSize(start_instruction, write_memory_rewrite_size);
	}

private:
	// Runtime branches/calls need to be adjusted if rx space is different to rw space.
	// Therefore can't mix GenBranch with GenBranchRuntime!

	template <typename R, typename... P>
	void GenCallRuntime(R (*function)(P...))
	{
		if (pinnedRegs && !inThunk)
		{
			genThunkCall(reinterpret_cast<uintptr_t>(function), al, true);
			return;
		}
		ptrdiff_t offset = reinterpret_cast<uintptr_t>(function) - reinterpret_cast<uintptr_t>(CC_RW2RX(GetBuffer()->GetStartAddress<void*>()));
		verify((offset & 3) == 0);
		if (offset < -128 * 1024 * 1024 || offset > 128 * 1024 * 1024)
		{
			Mov(x16, reinterpret_cast<uintptr_t>(function));
			Blr(x16);
		}
		else
		{
			Label function_label;
			BindToOffset(&function_label, offset);
			Bl(&function_label);
		}
	}

	void GenCall(DynaCode *function)
	{
		ptrdiff_t offset = reinterpret_cast<uintptr_t>(function) - GetBuffer()->GetStartAddress<uintptr_t>();
		verify(offset >= -128 * 1024 * 1024 && offset <= 128 * 1024 * 1024);
		verify((offset & 3) == 0);
		Label function_label;
		BindToOffset(&function_label, offset);
		Bl(&function_label);
	}

   template <typename R, typename... P>
	void GenBranchRuntime(R (*target)(P...), Condition cond = al)
	{
		if (pinnedRegs && !inThunk)
		{
			genThunkCall(reinterpret_cast<uintptr_t>(target), cond, false);
			return;
		}
		ptrdiff_t offset = reinterpret_cast<uintptr_t>(target) - reinterpret_cast<uintptr_t>(CC_RW2RX(GetBuffer()->GetStartAddress<void*>()));
		verify((offset & 3) == 0);
		if (offset < -128 * 1024 * 1024 || offset > 128 * 1024 * 1024)
		{
			if (cond == al)
			{
				Mov(x16, reinterpret_cast<uintptr_t>(target));
				Br(x16);
			}
			else
			{
				Label skip_target;
				Condition inverse_cond = (Condition)((u32)cond ^ 1);
				
				B(&skip_target, inverse_cond);
				Mov(x16, reinterpret_cast<uintptr_t>(target));
				Br(x16);
				Bind(&skip_target);
			}
		}
		else
		{
			Label target_label;
			BindToOffset(&target_label, offset);
			if (cond == al)
				B(&target_label);
			else
				B(&target_label, cond);
		}
	}

	// Deadcast: a C call while R0-R15 and T are pinned (pinnedRegs), through a thunk that writes them to
	// the context, keeps w4-w7, calls, and reloads them (the call may change them). A branch to a thunk is
	// a tail call; only functions with a thunk of their own can be branched to.
	void genThunkCall(uintptr_t function, Condition cond, bool call)
	{
		if (pendingThunks != nullptr)
		{
			for (PendingThunk& thunk : *pendingThunks)
				if (thunk.function == function)
				{
					if (call)
						Bl(&thunk.label);
					else
						B(&thunk.label, cond);
					return;
				}
			verify(call);
			Mov(x16, function);
			Bl(pendingCallThunk);
			return;
		}
		for (const auto& [f, thunk] : callThunks)
			if (f == function)
			{
				if (call)
					GenCall(thunk);
				else
					GenBranch(thunk, cond);
				return;
			}
		verify(call);
		Mov(x16, function);
		GenCall(callThunk);
	}

	// Deadcast: the pinned registers to and from the context
	void genPinnedStore()
	{
		for (int i = 0; i < 16; i += 2)
			Stp(Register(pinned_gregs[i], 32), Register(pinned_gregs[i + 1], 32), sh4_context_mem_operand((Sh4RegType)(reg_r0 + i)));
		Str(Register(pinned_T, 32), sh4_context_mem_operand(reg_sr_T));
		Str(w7, sh4_context_mem_operand(&sh4ctx.cycle_counter));	// the cycle counter (compileBlock)
		genPinnedFrStore();
	}
	void genPinnedLoad()
	{
		for (int i = 0; i < 16; i += 2)
			Ldp(Register(pinned_gregs[i], 32), Register(pinned_gregs[i + 1], 32), sh4_context_mem_operand((Sh4RegType)(reg_r0 + i)));
		Ldr(Register(pinned_T, 32), sh4_context_mem_operand(reg_sr_T));
		Ldr(w7, sh4_context_mem_operand(&sh4ctx.cycle_counter));
		genPinnedFrLoad();
	}
	// Deadcast: whether a vector's (FVn) four registers are pinned (s16-s31)
	bool pinnedVector(const shil_param& param) const {
		return pinnedRegs && param._reg >= reg_fr_0 && param._reg + 3 <= reg_fr_15;
	}
	// a vector (FVn, four registers) into v: from its pinned registers, else the context
	void genLoadVector(const VRegister& v, const shil_param& param)
	{
		if (pinnedVector(param))
		{
			// Deadcast: two zips and an insert (v7 scratch), not four inserts into the same register one after another
			const unsigned b = 16 + (param._reg - reg_fr_0);
			Zip1(v.V2S(), VRegister(b, 64).V2S(), VRegister(b + 1, 64).V2S());
			Zip1(v7.V2S(), VRegister(b + 2, 64).V2S(), VRegister(b + 3, 64).V2S());
			Mov(v.V2D(), 1, v7.V2D(), 0);
		}
		else
		{
			Add(x2, x28, param.reg_offset());
			Ld1(v.V4S(), MemOperand(x2));
		}
	}
	// v's four lanes to a vector (FVn): its pinned registers, else the context
	void genStoreVector(const shil_param& param, const VRegister& v)
	{
		if (pinnedVector(param))
			for (int i = 0; i < 4; i++)
				Mov(VRegister(16 + (param._reg - reg_fr_0) + i, 32), v.V4S(), i);
		else
		{
			Add(x2, x28, param.reg_offset());
			St1(v.V4S(), MemOperand(x2));
		}
	}

	// FR0-FR15, pinned in s16-s31
	void genPinnedFrStore()
	{
		for (int i = 0; i < 16; i += 2)
			Stp(VRegister(16 + i, 32), VRegister(17 + i, 32), sh4_context_mem_operand((Sh4RegType)(reg_fr_0 + i)));
	}
	void genPinnedFrLoad()
	{
		for (int i = 0; i < 16; i += 2)
			Ldp(VRegister(16 + i, 32), VRegister(17 + i, 32), sh4_context_mem_operand((Sh4RegType)(reg_fr_0 + i)));
	}

	// a light thunk: function's, else lightThunk, which calls x16. It keeps the host registers C may
	// change (the pinned R8-R15, T and FR0-FR15, w4-w7), on the stack; R0-R7 are in registers C keeps.
	void genLightThunk(uintptr_t function)
	{
		inThunk = true;
		// Deadcast: x16 holds the function (genThunk)
		UseScratchRegisterScope temps(this);
		temps.ExcludeAll();
		// Deadcast: 32 bits each, all they hold: a pair of them is one load, not two
		// (but x4, which may be a pointer: QueueGroup)
		Stp(w5, w6, MemOperand(sp, -128, PreIndex));
		Str(w18, MemOperand(sp, 8));
		// Deadcast: the cycle counter (w7) where C reads and changes it
		Str(w7, sh4_context_mem_operand(&sh4ctx.cycle_counter));
		for (int i = 8; i < 16; i += 2)
			Stp(Register(i, 32), Register(i + 1, 32), MemOperand(sp, 16 + (i - 8) * 4));
		Stp(x30, x4, MemOperand(sp, 48));
		// Deadcast: and FR0-FR15 (s16-s31)
		for (int i = 0; i < 16; i += 2)
			Stp(VRegister(16 + i, 32), VRegister(17 + i, 32), MemOperand(sp, 64 + i * 4));
		if (function == 0)
			Blr(x16);
		else
			GenCallRuntime((void (*)())function);
		for (int i = 0; i < 16; i += 2)
			Ldp(VRegister(16 + i, 32), VRegister(17 + i, 32), MemOperand(sp, 64 + i * 4));
		Ldp(x30, x4, MemOperand(sp, 48));
		for (int i = 8; i < 16; i += 2)
			Ldp(Register(i, 32), Register(i + 1, 32), MemOperand(sp, 16 + (i - 8) * 4));
		Ldr(w18, MemOperand(sp, 8));
		Ldp(w5, w6, MemOperand(sp, 128, PostIndex));
		Ldr(w7, sh4_context_mem_operand(&sh4ctx.cycle_counter));
		Ret();
		inThunk = false;
	}

	// a thunk (genThunkCall): function's, else callThunk, which calls x16
	void genThunk(uintptr_t function)
	{
		inThunk = true;
		// Deadcast: x16 holds the function: no macro may take it as its scratch (vixl then stops)
		UseScratchRegisterScope temps(this);
		temps.ExcludeAll();
		const int save = offsetof(Sh4Context, jitSave);
		Str(x30, MemOperand(x28, save));
		Stp(x4, x5, MemOperand(x28, save + 16));	// (out of a pair of w's reach)
		Str(w6, MemOperand(x28, save + 32));
		genPinnedStore();
		if (function == 0)
			Blr(x16);
		else
			GenCallRuntime((void (*)())function);
		genPinnedLoad();
		Ldr(w6, MemOperand(x28, save + 32));
		Ldp(x4, x5, MemOperand(x28, save + 16));
		Ldr(x30, MemOperand(x28, save));
		Ret();
		inThunk = false;
	}

	void GenBranch(DynaCode *code, Condition cond = al)
	{
		ptrdiff_t offset = reinterpret_cast<uintptr_t>(code) - GetBuffer()->GetStartAddress<uintptr_t>();
		verify(offset >= -128 * 1024 * 1024 && offset < 128 * 1024 * 1024);
		verify((offset & 3) == 0);
		Label code_label;
		BindToOffset(&code_label, offset);
		if (cond == al)
			B(&code_label);
		else
			B(&code_label, cond);
	}

	// Deadcast: the store queue writes whose address raised an exception (shop_pref), at the end of the
	// block; a list, as the labels must stay where they are
	struct PrefSlowPath
	{
		Label entry;
		Label back;
		shil_param addr;
		int addrHost = -1;	// the address's host register, when allocated (pinned): the context lacks it
		u32 pc;
		std::vector<Arm64RegAlloc::DirtyReg> dirty;
	};
	std::list<PrefSlowPath> prefSlowPaths;

	void genPrefSlowPaths()
	{
		if (prefSlowPaths.empty())
			return;
		for (PrefSlowPath& slow : prefSlowPaths)
		{
			Bind(&slow.entry);
			genWriteBackDirty(slow.dirty);
			// the address from the context, complete now
			if (slow.addr.is_imm())
				Mov(w0, slow.addr._imm);
			else if (slow.addrHost >= 0)
				Mov(w0, Register(slow.addrHost, 32));
			else
				Ldr(w0, sh4_context_mem_operand(slow.addr._reg));
			Mov(x1, x28);
			Mov(w2, slow.pc);
			GenCallRuntime(do_sqw_mmu_no_ex);
			B(&slow.back);
		}
		prefSlowPaths.clear();
	}

	// Deadcast: an MMU access through the current ASID's window (x27): one load or store, [x27, vaddr].
	// Faulting RAM is mapped by the fault handler; anything else goes to the access's stub at the end of
	// the block (genMmuAccessStubs), which writes back registers, calls mmuRead or mmuWrite and reloads
	// x27 after a write (the ASID may change).
	struct MmuAccess
	{
		Label stub;
		Label next;
		u32 accessOffset = 0;
		Register vaddr;
		u32 write;
		u32 pc;
		u32 site;		// its instruction's SH4 address
		std::vector<Arm64RegAlloc::DirtyReg> dirty;	// to write back first (regalloc.mmuDirty)
		u32 size = 0;
		CPURegister data;
		VRegister first, second;	// an FP pair's: apart in the access (ldp, stp), together in data for the stub
		int matrix;			// matrixLoaded, to load again after a call
	};
	std::list<MmuAccess> mmuAccesses;

	// Deadcast: the accesses go through a window, [x27, address]: the MMU's ASID's, or without the MMU the
	// dynarec's (addrspace.h)
	bool windowAccesses() const {
		return mmu_enabled() || addrspace::window != nullptr;
	}

	MmuAccess& genMmuAccess(const shil_opcode& op, u32 write, const Register& vaddr)
	{
		mmuAccesses.emplace_back();
		MmuAccess& access = mmuAccesses.back();
		access.vaddr = vaddr;
		access.write = write;
		access.pc = block->vaddr + op.guest_offs - (op.delay_slot ? 2 : 0);
		access.site = block->vaddr + op.guest_offs;
		access.dirty = regalloc.mmuDirty;
		access.matrix = matrixLoaded;
		return access;
	}

	// Deadcast: the dispatch cache's index for the pc in w29 (MmuDispatchEntries, 2^14): its bits 1-14 folded with the
	// next 14, so that code 32 KB apart does not share entries
	void genDispatchIndex(const Register& index)
	{
		static_assert(MmuDispatchEntries == 1 << 14 && sizeof(MmuDispatchEntry) == 16);
		Eor(index, w29, Operand(w29, LSR, 14));
		Ubfx(index, index, 1, 14);
	}
	// x2: the dispatch cache's entry for the pc in w29 (the window's, else mmuDispatchCache); w1 scratch
	void genDispatchEntry()
	{
		if (mmuwin::current != nullptr)
			Sub(x2, x27, mmuwin::DispatchCacheOffset);	// the window's (deadcast/mmuwindows.h)
		else
			Mov(x2, reinterpret_cast<uintptr_t>(mmuDispatchCache));
		genDispatchIndex(w1);
		Add(x2, x2, Operand(x1, LSL, 4));
	}
	// Deadcast: x0: its code if it is that pc's, else to notCached, x2 its entry. An odd pc is never there: an entry
	// emptied holds one whose entry is another (MmuDispatchEntry::empty)
	void genDispatchLookup(Label *notCached)
	{
		genDispatchEntry();
		static_assert(offsetof(MmuDispatchEntry, vaddr) == 0 && offsetof(MmuDispatchEntry, code) == 8);
		Ldp(x3, x0, MemOperand(x2));
		Cmp(w3, w29);
		B(notCached, ne);
	}

	void genReloadWindow()
	{
		// x16: scratch (x9 holds R9 when pinned)
		Mov(x16, reinterpret_cast<uintptr_t>(&mmuwin::current));
		Ldr(x27, MemOperand(x16));
	}

	// Deadcast: in a store's stub without the MMU, main RAM (at P0, P1, P2) where the 64 bytes around hold nothing of a
	// protected block (bm_codeBits) stored through the RAM's next view, never locked (bm_CodeWrite), and on to the
	// next op; anything else falls through to the handler. A store goes to its stub for good once it has written
	// next to code (storeToStub), and Shenmue's matrices share their pages with code: over a million stores a second.
	// w3 and x16 scratch.
	void genStubRamStore(MmuAccess& access)
	{
		Label handler;
		// the address's top 6 bits: 03 (0C000000-0FFFFFFF), 23 (8C...), 2B (AC...)
		Lsr(w3, access.vaddr, 26);
		Mov(x16, (1ull << 0x03) | (1ull << 0x23) | (1ull << 0x2B));
		Lsr(x16, x16, x3);
		Tbz(w16, 0, &handler);
		Ubfx(w3, access.vaddr, 6, __builtin_ctz(RAM_MASK + 1) - 6);
		Mov(x16, reinterpret_cast<uintptr_t>(bm_codeBits));
		Ldr(x16, MemOperand(x16, x3, LSL, 3));
		Cbnz(x16, &handler);
		Ubfx(w3, access.vaddr, 0, __builtin_ctz(RAM_MASK + 1));
		Mov(x16, reinterpret_cast<uintptr_t>(&mem_b[RAM_SIZE]));
		const MemOperand addr(x16, x3);
		switch (access.size)
		{
		case 1:
			Strb(Register(access.data.GetCode(), 32), addr);
			break;
		case 2:
			Strh(Register(access.data.GetCode(), 32), addr);
			break;
		case 4:
			if (access.data.IsVRegister())
				Str(VRegister(access.data.GetCode(), 32), addr);
			else
				Str(Register(access.data.GetCode(), 32), addr);
			break;
		default:
			Str(data64(access), addr);
			break;
		}
		B(&access.next);
		Bind(&handler);
	}

	void genMmuAccessStubs()
	{
		if (mmuAccesses.empty())
			return;
		for (MmuAccess& access : mmuAccesses)
		{
			Bind(&access.stub);
			if (access.write && access.second.IsValid())
				Zip1(v0.V2S(), VRegister(access.first.GetCode(), 64).V2S(), VRegister(access.second.GetCode(), 64).V2S());
			if (access.write && access.size >= 4)
			{
				// the store queues (vertices for the TA), written here: sq_buffer, at the context's start
				Label notStoreQueue;
				Lsr(w3, access.vaddr, 26);
				Cmp(w3, 0x38);
				B(&notStoreQueue, ne);
				And(x3, access.vaddr.X(), 0x3f);
				if (access.size == 8)
					Str(data64(access), MemOperand(x28, x3));
				else if (access.data.IsVRegister())
					Str(VRegister(access.data.GetCode(), 32), MemOperand(x28, x3));
				else
					Str(Register(access.data.GetCode(), 32), MemOperand(x28, x3));
				B(&access.next);
				Bind(&notStoreQueue);
			}
			if (!mmu_enabled())
			{
				// Deadcast: without the MMU, what the window does not map (registers, the 32-bit VRAM
				// path, AICA RAM written): its handler, no exception to raise
				if (access.write)
				{
					genStubRamStore(access);
					if (access.size == 8)
						genData64ToX2(access);
					else if (access.data.IsVRegister())
						Fmov(w2, VRegister(access.data.GetCode(), 32));
					else
						Mov(w2, Register(access.data.GetCode(), 32));
					if (!access.vaddr.Is(w0))
						Mov(w0, access.vaddr);
					switch (access.size)
					{
					case 1:
						Uxtb(w1, w2);
						GenCallRuntime(addrspace::write8);
						break;
					case 2:
						Uxth(w1, w2);
						GenCallRuntime(addrspace::write16);
						break;
					case 4:
						Mov(w1, w2);
						GenCallRuntime(addrspace::write32);
						break;
					default:
						Mov(x1, x2);
						GenCallRuntime(addrspace::write64);
						break;
					}
				}
				else
				{
					if (!access.vaddr.Is(w0))
						Mov(w0, access.vaddr);
					switch (access.size)
					{
					case 1:
						GenCallRuntime(addrspace::read8SX32);
						break;
					case 2:
						GenCallRuntime(addrspace::read16SX32);
						break;
					case 4:
						GenCallRuntime(addrspace::read32);
						break;
					default:
						GenCallRuntime(addrspace::read64);
						break;
					}
					genReadResult(access);
				}
				genReloadMatrix(access.matrix);
				B(&access.next);
				block->mmuStubs.emplace_back(access.accessOffset, (u32)access.stub.GetLocation());
				block->mmuSites.push_back(access.site);
				continue;
			}
			genWriteBackDirty(access.dirty);
			if (access.write)
			{
				// the data first, from w1 maybe (GenWriteMemory), which takes the pc
				if (access.size == 8)
					genData64ToX2(access);
				else if (access.data.IsVRegister())
					Fmov(w2, VRegister(access.data.GetCode(), 32));
				else
					Mov(w2, Register(access.data.GetCode(), 32));
				if (!access.vaddr.Is(w0))
					Mov(w0, access.vaddr);
				Mov(w1, access.pc);
				switch (access.size)
				{
				case 1:
					GenCallRuntime(mmuWrite8);
					break;
				case 2:
					GenCallRuntime(mmuWrite16);
					break;
				case 4:
					GenCallRuntime(mmuWrite32);
					break;
				default:
					GenCallRuntime(mmuWrite64);
					break;
				}
				genReloadWindow();
			}
			else
			{
				if (!access.vaddr.Is(w0))
					Mov(w0, access.vaddr);
				Mov(w1, access.pc);
				switch (access.size)
				{
				case 1:
					GenCallRuntime(mmuRead8);
					break;
				case 2:
					GenCallRuntime(mmuRead16);
					break;
				case 4:
					GenCallRuntime(mmuRead32);
					break;
				default:
					GenCallRuntime(mmuRead64);
					break;
				}
				genReadResult(access);
			}
			genReloadMatrix(access.matrix);
			B(&access.next);
			block->mmuStubs.emplace_back(access.accessOffset, (u32)access.stub.GetLocation());
			block->mmuSites.push_back(access.site);
		}
		mmuAccesses.clear();
	}

	// Deadcast: an access's 64-bit data: an FP pair's, in a D register (the access's d form, GenReadMemory and
	// GenWriteMemory), else x1 (written) or x0 (read)
	static bool pairData(const MmuAccess& access) {
		return access.size == 8 && access.data.IsVRegister();
	}
	CPURegister data64(const MmuAccess& access) const {
		return pairData(access) ? CPURegister(VRegister(access.data.GetCode(), 64)) : CPURegister(x1);
	}
	void genData64ToX2(const MmuAccess& access)
	{
		if (pairData(access))
			Fmov(x2, VRegister(access.data.GetCode(), 64));
		else
			Mov(x2, x1);
	}
	// a stub's read, its result (w0, x0) where the access leaves it
	void genReadResult(const MmuAccess& access)
	{
		if (pairData(access))
		{
			Fmov(VRegister(access.data.GetCode(), 64), x0);
			if (access.second.IsValid())
				Mov(access.second, VRegister(access.data.GetCode(), 128).V4S(), 1);
		}
		else if (access.data.IsVRegister())
			Fmov(VRegister(access.data.GetCode(), 32), w0);
		else if (access.size != 8 && access.data.GetCode() != 0)
			Mov(Register(access.data.GetCode(), 32), w0);
	}

	void genWriteBackDirty(const std::vector<Arm64RegAlloc::DirtyReg>& dirty)
	{
		for (const auto& d : dirty)
		{
			if (d.isFloat)
				Str(VRegister(d.host_reg, 32), sh4_context_mem_operand(d.reg));
			else
				Str(Register(d.host_reg, 32), sh4_context_mem_operand(d.reg));
		}
	}

	void genMmuLookup(const shil_opcode& op, u32 write)
	{
		if (mmu_enabled())
		{
			Label inCache;
			Label done;

			// the kernel's half is not translated, as the page cache has it (P1, P2, P4)
			Tbnz(w0, 31, &done);
			Lsr(w1, w0, 12);
			Mov(x2, reinterpret_cast<uintptr_t>(mmuAddressLUT));
			Ldr(x1, MemOperand(x2, x1, LSL, 3));
			Cbnz(x1, &inCache);
			genWriteBackDirty(regalloc.mmuDirty);
			Mov(w1, write);
			Mov(w2, block->vaddr + op.guest_offs - (op.delay_slot ? 2 : 0));	// pc
			GenCallRuntime(mmuDynarecLookup);
			B(&done);
			Bind(&inCache);
			// the physical address: the host address less the memory map's base
			Add(x1, x1, Operand(w0, UXTW));
			Mov(x2, reinterpret_cast<uintptr_t>(addrspace::ram_base));
			Sub(x0, x1, x2);
			Bind(&done);
		}
	}

	// Deadcast: whether a memory access can take the compact form (GenReadMemory, GenWriteMemory): the
	// handlers its rewrite calls must be in reach of a single bl
	bool compactMemAccess(const shil_opcode& op, bool optimise)
	{
		if (!optimise || !addrspace::virtmemEnabled() || (mmu_enabled() && mmuwin::current == nullptr))
			return false;
		if (pinnedRegs)
			return true;	// the calls go through the thunks, at hand
		const uintptr_t here = reinterpret_cast<uintptr_t>(CC_RW2RX(GetBuffer()->GetStartAddress<void*>()));
		for (uintptr_t f : { reinterpret_cast<uintptr_t>(addrspace::read8SX32), reinterpret_cast<uintptr_t>(addrspace::read16SX32),
				reinterpret_cast<uintptr_t>(addrspace::read32), reinterpret_cast<uintptr_t>(addrspace::read64),
				reinterpret_cast<uintptr_t>(addrspace::write8), reinterpret_cast<uintptr_t>(addrspace::write16),
				reinterpret_cast<uintptr_t>(addrspace::write32), reinterpret_cast<uintptr_t>(addrspace::write64) })
		{
			ptrdiff_t offset = f - here;
			if (offset < -120 * 1024 * 1024 || offset > 120 * 1024 * 1024)
				return false;
		}
		return true;
	}

	// Deadcast: a timer's count into w3, as read_TMU_TCNTch computes it; run out (read_TMU_TCNT reloads it), to slow.
	// x2, x3 and x16 scratch.
	void genTmuCount(int ch, Label *slow)
	{
		Mov(x2, reinterpret_cast<uintptr_t>(sh4SchedFfb));
		Ldr(x2, MemOperand(x2));
		Ldrsw(x3, sh4_context_mem_operand(&sh4ctx.sh4_sched_next));
		Sub(x2, x2, x3);
		if (pinnedRegs)
			Sxtw(x3, w7);
		else
			Ldrsw(x3, sh4_context_mem_operand(&sh4ctx.cycle_counter));
		Sub(x2, x2, x3);
		Add(x2, x2, SH4_TIMESLICE);
		Mov(x16, reinterpret_cast<uintptr_t>(&tmuShift[ch]));
		Ldr(w3, MemOperand(x16));
		Lsr(x2, x2, x3);
		Mov(x16, reinterpret_cast<uintptr_t>(&tmuMask[ch]));
		Ldr(x3, MemOperand(x16));
		And(x2, x2, x3);
		Mov(x16, reinterpret_cast<uintptr_t>(&tmuChBase[ch]));
		Ldr(x3, MemOperand(x16));
		Subs(x3, x3, x2);
		B(slow, mi);
	}

	void GenReadMemory(const shil_opcode& op, size_t opid, bool optimise)
	{
		if (GenReadMemoryImmediate(op))
			return;

		if (compactMemAccess(op, optimise))
		{
			// Deadcast: the address from the register it is in, the value loaded straight into its
			// register: under the MMU through the window (genMmuAccess), else ubfx and load, which
			// rewrite() turns into a handler call (GenMemoryRewrite).
			const Register& raddr = GenMemAddr(op);
			MmuAccess *mmu = windowAccesses() ? &genMmuAccess(op, 0, raddr) : nullptr;
			CPURegister dest = op.size == 8 ? CPURegister(x0) : CPURegister(w0);
			if (op.size != 8 && regalloc.IsAllocg(op.rd))
				dest = regalloc.MapRegister(op.rd);
			else if (op.size == 4 && regalloc.IsAllocf(op.rd))
				dest = regalloc.MapVRegister(op.rd);
			auto tmuSite = tmuReadSites.end();
			if (mmu != nullptr && op.size == 4 && !dest.IsVRegister())
				tmuSite = tmuReadSites.find(block->vaddr + op.guest_offs);
			if (tmuSite != tmuReadSites.end())
			{
				// Deadcast: a timer's count (genTmuCount); another address, or the count run out, through the stub
				Mov(w3, tmuSite->second);
				Cmp(raddr, w3);
				B(&mmu->stub, ne);
				genTmuCount(tmuChannel(tmuSite->second), &mmu->stub);
				mmu->accessOffset = (u32)GetBuffer()->GetCursorOffset();
				Mov(dest.W(), w3);
				Bind(&mmu->next);
				mmu->size = op.size;
				mmu->data = dest;
				if (dest.Is(w0))
					host_reg_to_shil_param(op.rd, dest);
				return;
			}
			if (mmu != nullptr && op.size == 8 && regalloc.IsAllocf(op.rd))
			{
				// Deadcast: an FP pair (fmov.d, or two fmov.s merged): each half straight into its register (the stub
				// has the 64 bits in the first's D register, and splits them)
				const VRegister first = regalloc.MapVRegister(op.rd, 0);
				const VRegister second = regalloc.MapVRegister(op.rd, 1);
				const VRegister d = VRegister(first.GetCode(), 64);
				Add(x3, x27, Operand(raddr, UXTW));
				mmu->accessOffset = (u32)GetBuffer()->GetCursorOffset();
				Ldp(first, second, MemOperand(x3));
				Bind(&mmu->next);
				mmu->size = 8;
				mmu->data = d;
				mmu->second = second;
				return;
			}
			if (mmu != nullptr)
			{
				const MemOperand addr(x27, raddr, UXTW);
				mmu->accessOffset = (u32)GetBuffer()->GetCursorOffset();
				switch (op.size)
				{
				case 1:
					Ldrsb(dest.W(), addr);
					break;
				case 2:
					Ldrsh(dest.W(), addr);
					break;
				case 4:
					if (dest.IsVRegister())
						Ldr(dest.S(), addr);
					else
						Ldr(dest.W(), addr);
					break;
				case 8:
					Ldr(x0, addr);
					break;
				}
				Bind(&mmu->next);
				mmu->size = op.size;
				mmu->data = dest;
				if (dest.Is(w0) || dest.Is(x0))
					host_reg_to_shil_param(op.rd, dest);
				return;
			}
			Instruction *start_instruction = GetCursorAddress<Instruction *>();
			// without the MMU, x27 is the memory map's base
			Ubfx(x1, raddr.X(), 0, 29);
			switch (op.size)
			{
			case 1:
				Ldrsb(dest.W(), MemOperand(x27, x1));
				break;
			case 2:
				Ldrsh(dest.W(), MemOperand(x27, x1));
				break;
			case 4:
				if (dest.IsVRegister())
					Ldr(dest.S(), MemOperand(x27, x1));
				else
					Ldr(dest.W(), MemOperand(x27, x1));
				break;
			case 8:
				Ldr(x0, MemOperand(x27, x1));
				break;
			}
			EnsureCodeSize(start_instruction, compact_read_size);
			if (dest.Is(w0) || dest.Is(x0))
				host_reg_to_shil_param(op.rd, dest);
			return;
		}

		GenMemAddr(op, &w0);
		genMmuLookup(op, 0);

		if (!optimise || !GenReadMemoryFast(op, opid))
			GenReadMemorySlow(op.size);

		if (op.size < 8)
			host_reg_to_shil_param(op.rd, w0);
		else
			host_reg_to_shil_param(op.rd, x0);
	}

	// Deadcast: a hardware register's handler, at an address known here: the light thunk, as for one found at run time
	// (addrspace::read32 and the others)
	void genHandlerCall(void *handler)
	{
		if (!pinnedRegs)
		{
			GenCallRuntime((void (*)())handler);
			return;
		}
		Mov(x16, reinterpret_cast<uintptr_t>(handler));
		GenCall(lightThunk);
	}

	bool GenReadMemoryImmediate(const shil_opcode& op)
	{
		if (!op.rs1.is_imm())
			return false;
		void *ptr;
		bool isram;
		u32 addr;
		if (!rdv_readMemImmediate(op.rs1._imm, op.size, ptr, isram, addr, block))
			return false;

		if (isram)
		{
			Ldr(x1, reinterpret_cast<uintptr_t>(ptr));	// faster than Mov
			if (regalloc.IsAllocAny(op.rd))
			{
				switch (op.size)
				{
				case 1:
					Ldrsb(regalloc.MapRegister(op.rd), MemOperand(x1));
					break;

				case 2:
					Ldrsh(regalloc.MapRegister(op.rd), MemOperand(x1));
					break;

				case 4:
					if (op.rd.is_r32f())
						Ldr(regalloc.MapVRegister(op.rd), MemOperand(x1));
					else
						Ldr(regalloc.MapRegister(op.rd), MemOperand(x1));
					break;

				case 8:
					Ldp(regalloc.MapVRegister(op.rd, 0), regalloc.MapVRegister(op.rd, 1), MemOperand(x1));
					break;

				default:
					die("Invalid size");
					break;
				}
			}
			else
			{
				switch (op.size)
				{
				case 1:
					Ldrsb(w1, MemOperand(x1));
					break;

				case 2:
					Ldrsh(w1, MemOperand(x1));
					break;

				case 4:
					Ldr(w1, MemOperand(x1));
					break;

				case 8:
					Ldr(x1, MemOperand(x1));
					break;

				default:
					die("Invalid size");
					break;
				}
				if (op.size == 8)
					Str(x1, sh4_context_mem_operand(op.rd._reg));
				else
					Str(w1, sh4_context_mem_operand(op.rd._reg));
			}
		}
		else
		{
			// Not RAM
			if (op.size == 8)
			{
				// Need to call the handler twice
				Mov(w0, addr);
				genHandlerCall(ptr);
				if (regalloc.IsAllocf(op.rd))
					Fmov(regalloc.MapVRegister(op.rd, 0), w0);
				else
					Str(w0, sh4_context_mem_operand(op.rd._reg));

				Mov(w0, addr + 4);
				genHandlerCall(ptr);
				if (regalloc.IsAllocf(op.rd))
					Fmov(regalloc.MapVRegister(op.rd, 1), w0);
				else
					Str(w0, sh4_context_mem_operand((Sh4RegType)(op.rd._reg + 1)));
			}
			else
			{
				Mov(w0, addr);

				switch(op.size)
				{
				case 1:
					genHandlerCall(ptr);
					Sxtb(w0, w0);
					break;

				case 2:
					genHandlerCall(ptr);
					Sxth(w0, w0);
					break;

				case 4:
					if (!mmu_enabled() && tmuChannel(op.rs1._imm) >= 0)
					{
						// Deadcast: a timer's count inline; run out, the handler
						Label slow, done;
						genTmuCount(tmuChannel(op.rs1._imm), &slow);
						Mov(w0, w3);
						B(&done);
						Bind(&slow);
						genHandlerCall(ptr);
						Bind(&done);
					}
					else
						genHandlerCall(ptr);
					break;

				default:
					die("Invalid size");
					break;
				}

				if (regalloc.IsAllocg(op.rd))
					Mov(regalloc.MapRegister(op.rd), w0);
				else
				{
					verify(regalloc.IsAllocf(op.rd));
					Fmov(regalloc.MapVRegister(op.rd), w0);
				}
			}
		}

		return true;
	}

	bool GenReadMemoryFast(const shil_opcode& op, size_t opid)
	{
		// Direct memory access. Need to handle SIGSEGV and rewrite block as needed. See rewrite()
		if (!addrspace::virtmemEnabled())
			return false;

		Instruction *start_instruction = GetCursorAddress<Instruction *>();

		// WARNING: the rewrite code relies on having 2 ops before the memory access
		// Update rewrite (and perhaps read_memory_rewrite_size) if adding or removing code
		Ubfx(x1, x0, 0, 29);
		Add(x1, x1, sizeof(Sh4Context), LeaveFlags);

		switch (op.size)
		{
		case 1:
			Ldrsb(w0, MemOperand(x28, x1));
			break;

		case 2:
			Ldrsh(w0, MemOperand(x28, x1));
			break;

		case 4:
			Ldr(w0, MemOperand(x28, x1));
			break;

		case 8:
			Ldr(x0, MemOperand(x28, x1));
			break;
		}
		EnsureCodeSize(start_instruction, read_memory_rewrite_size);

		return true;
	}

	void GenWriteMemory(const shil_opcode& op, size_t opid, bool optimise)
	{
		if (genQueueGroupStore(op, opid) || GenWriteMemoryImmediate(op, optimise))
			return;

		if (compactMemAccess(op, optimise))
		{
			// Deadcast: as GenReadMemory, stored straight from the register the value is in
			const Register& raddr = GenMemAddr(op);
			MmuAccess *mmu = windowAccesses() ? &genMmuAccess(op, 1, raddr) : nullptr;
			CPURegister data = w1;
			const bool toQueue = mmu != nullptr && op.size >= 4 && sqStoreSites.count(block->vaddr + op.guest_offs) != 0;
			if (op.size == 8 && mmu != nullptr && regalloc.IsAllocf(op.rs2) && !toQueue)
			{
				// Deadcast: an FP pair, each half straight from its register (the stub puts them together in d0)
				mmu->first = regalloc.MapVRegister(op.rs2, 0);
				mmu->second = regalloc.MapVRegister(op.rs2, 1);
				Add(x3, x27, Operand(raddr, UXTW));
				mmu->accessOffset = (u32)GetBuffer()->GetCursorOffset();
				Stp(mmu->first, mmu->second, MemOperand(x3));
				Bind(&mmu->next);
				mmu->size = 8;
				mmu->data = d0;
				return;
			}
			if (op.size == 8 && mmu != nullptr && regalloc.IsAllocf(op.rs2))
			{
				// Deadcast: an FP pair: its two registers zipped into d0, stored with str d (the stubs take it there)
				Zip1(v0.V2S(), regalloc.MapVRegister(op.rs2, 0).V2S(), regalloc.MapVRegister(op.rs2, 1).V2S());
				data = d0;
			}
			else if (op.size == 8)
			{
				shil_param_to_host_reg(op.rs2, x1);
				data = x1;
			}
			else if (regalloc.IsAllocg(op.rs2))
				data = regalloc.MapRegister(op.rs2);
			else if (op.size == 4 && regalloc.IsAllocf(op.rs2))
				data = regalloc.MapVRegister(op.rs2);
			else
				shil_param_to_host_reg(op.rs2, w1);
			// (under the MMU too: the store queues are in P4, never translated)
			if (toQueue)
			{
				// Deadcast: a store seen writing to the store queues: straight to sq_buffer (the context's start);
				// another address through its stub
				Lsr(w3, raddr, 26);
				Cmp(w3, 0x38);
				B(&mmu->stub, ne);
				And(x3, raddr.X(), 0x3f);
				mmu->accessOffset = (u32)GetBuffer()->GetCursorOffset();
				if (op.size == 8)
					Str(data, MemOperand(x28, x3));
				else if (data.IsVRegister())
					Str(data.S(), MemOperand(x28, x3));
				else
					Str(data.W(), MemOperand(x28, x3));
				Bind(&mmu->next);
				mmu->size = op.size;
				mmu->data = data;
				return;
			}
			if (mmu != nullptr)
			{
				const MemOperand addr(x27, raddr, UXTW);
				mmu->accessOffset = (u32)GetBuffer()->GetCursorOffset();
				switch (op.size)
				{
				case 1:
					Strb(data.W(), addr);
					break;
				case 2:
					Strh(data.W(), addr);
					break;
				case 4:
					if (data.IsVRegister())
						Str(data.S(), addr);
					else
						Str(data.W(), addr);
					break;
				case 8:
					Str(data, addr);
					break;
				}
				Bind(&mmu->next);
				mmu->size = op.size;
				mmu->data = data;
				return;
			}
			Instruction *start_instruction = GetCursorAddress<Instruction *>();
			Ubfx(x7, raddr.X(), 0, 29);
			switch (op.size)
			{
			case 1:
				Strb(data.W(), MemOperand(x27, x7));
				break;
			case 2:
				Strh(data.W(), MemOperand(x27, x7));
				break;
			case 4:
				if (data.IsVRegister())
					Str(data.S(), MemOperand(x27, x7));
				else
					Str(data.W(), MemOperand(x27, x7));
				break;
			case 8:
				Str(x1, MemOperand(x27, x7));
				break;
			}
			EnsureCodeSize(start_instruction, compact_write_size);
			return;
		}

		GenMemAddr(op, &w0);
		genMmuLookup(op, 1);

		if (op.size != 8)
			shil_param_to_host_reg(op.rs2, w1);
		else
			shil_param_to_host_reg(op.rs2, x1);
		if (optimise && GenWriteMemoryFast(op, opid))
			return;

		GenWriteMemorySlow(op.size);
		if (mmu_enabled())
			// Deadcast: it may have written PTEH, changing the ASID and its window
			genReloadWindow();
	}

	bool GenWriteMemoryImmediate(const shil_opcode& op, bool optimise)
	{
		if (!op.rs1.is_imm())
			return false;

		void *ptr;
		bool isram;
		u32 addr;
		if (!rdv_writeMemImmediate(op.rs1._imm, op.size, ptr, isram, addr, block))
			return false;
		// Deadcast: to RAM through the window, with a stub to go to when it writes next to protected code
		if (isram && (addr & 0x1C000000) == 0x0C000000 && !mmu_enabled() && windowAccesses()
				&& compactMemAccess(op, optimise))
			return false;

		if (isram)
		{
			Register reg2;
			if (op.rs2.is_imm())
			{
				Mov(w1, op.rs2._imm);
				reg2 = w1;
			}
			else if (regalloc.IsAllocg(op.rs2))
			{
				reg2 = regalloc.MapRegister(op.rs2);
			}
			else if (op.size == 8)
			{
				shil_param_to_host_reg(op.rs2, x1);
				reg2 = x1;
			}
			else if (regalloc.IsAllocf(op.rs2))
			{
				Fmov(w1, regalloc.MapVRegister(op.rs2));
				reg2 = w1;
			}
			else
				die("Invalid rs2 param");

			Ldr(x0, reinterpret_cast<uintptr_t>(ptr));
			switch (op.size)
			{
			case 1:
				Strb(reg2, MemOperand(x0));
				break;

			case 2:
				Strh(reg2, MemOperand(x0));
				break;

			case 4:
				Str(reg2, MemOperand(x0));
				break;

			case 8:
				Str(reg2, MemOperand(x0));
				break;

			default:
				die("Invalid size");
				break;
			}
		}
		else
		{
			// Not RAM
			Mov(w0, addr);
			shil_param_to_host_reg(op.rs2, x1);
			if (op.size == 8)
			{
				// Need to call the handler twice
				genHandlerCall(ptr);

				Mov(w0, addr + 4);
				shil_param_to_host_reg(op.rs2, x1);
				Lsr(x1, x1, 32);
				genHandlerCall(ptr);
			}
			else
			{
				if (op.size == 1)
					Uxtb(w1, w1);
				else if (op.size == 2)
					Uxth(w1, w1);
				genHandlerCall(ptr);
			}
			if (mmu_enabled())
				// Deadcast: it may have written PTEH, changing the ASID and its window
				genReloadWindow();
		}

		return true;
	}

	bool GenWriteMemoryFast(const shil_opcode& op, size_t opid)
	{
		// Direct memory access. Need to handle SIGSEGV and rewrite block as needed. See rewrite()
		if (!addrspace::virtmemEnabled())
			return false;

		Instruction *start_instruction = GetCursorAddress<Instruction *>();

		// WARNING: the rewrite code relies on having 2 ops before the memory access
		// Update rewrite (and perhaps write_memory_rewrite_size) if adding or removing code
		// Deadcast: x2 scratch (w7 is the cycle counter when the registers are pinned)
		Ubfx(x2, x0, 0, 29);
		Add(x2, x2, sizeof(Sh4Context), LeaveFlags);

		switch(op.size)
		{
		case 1:
			Strb(w1, MemOperand(x28, x2));
			break;

		case 2:
			Strh(w1, MemOperand(x28, x2));
			break;

		case 4:
			Str(w1, MemOperand(x28, x2));
			break;

		case 8:
			Str(x1, MemOperand(x28, x2));
			break;
		}
		EnsureCodeSize(start_instruction, write_memory_rewrite_size);

		return true;
	}

	void EnsureCodeSize(Instruction *start_instruction, int code_size)
	{
		while (GetCursorAddress<Instruction *>() - start_instruction < code_size * kInstructionSize)
			Nop();
		verify (GetCursorAddress<Instruction *>() - start_instruction == code_size * kInstructionSize);
	}

	void CheckBlock(bool force_checks, RuntimeBlockInfo* block)
	{
		if (mmu_enabled())
		{
			// Verify that pc == block->vaddr
			// Deadcast: inline, the failure out of line (genBlockChecksFailed); a linked exit to this
			// vaddr enters past it (linkedEntry)
			// Deadcast: the pc in w29, where every entry at a block's start has it (no_update, the exits,
			// the stubs after their calls); nothing stores it in the context on the way
			Mov(w0, block->vaddr);
			Cmp(w29, w0);
			B(&pcCheckFailed, ne);
			block->pcCheckSize = (u32)GetBuffer()->GetCursorOffset();
		}

		if (force_checks)
		{
			// Verify that the block hasn't been modified
			Label blockcheck_fail;
			s32 sz = block->sh4_code_size;
			u8* ptr = GetMemPtr(block->addr, sz);
			if (ptr != NULL)
			{
				Ldr(x1, reinterpret_cast<uintptr_t>(ptr));

				while (sz > 0)
				{
					if (sz >= 8)
					{
						Ldr(x2, MemOperand(x1, 8, PostIndex));
						Ldr(x3, *(u64*)ptr);
						Cmp(x2, x3);
						sz -= 8;
						ptr += 8;
					}
					else if (sz >= 4)
					{
						Ldr(w2, MemOperand(x1, 4, PostIndex));
						Ldr(w3, *(u32*)ptr);
						Cmp(w2, w3);
						sz -= 4;
						ptr += 4;
					}
					else
					{
						Ldrh(w2, MemOperand(x1, 2, PostIndex));
						Mov(w3, *(u16*)ptr);
						Cmp(w2, w3);
						sz -= 2;
						ptr += 2;
					}
					B(ne, &blockcheck_fail);
				}
			}

			Label blockcheck_success;
			B(&blockcheck_success);
			Bind(&blockcheck_fail);
			// Deadcast: the block's own pc for rdv_BlockCheckFail (a linked entry passes no pc in w29)
			Mov(w1, block->vaddr);
			Str(w1, sh4_context_mem_operand(&sh4ctx.pc));
			Mov(w0, block->addr);
			GenBranch(blockCheckFail);

			Bind(&blockcheck_success);
		}

		block->fpuCheckSize = block->pcCheckSize;
		if (mmu_enabled() && block->has_fpu_op)
		{
			// Verify that the FPU is enabled
			// Deadcast: inline, the exception out of line (genBlockChecksFailed)
			Ldr(w3, sh4_context_mem_operand(&sh4ctx.sr.status));
			genRareBranch(w3, 15, fpuDisabledNear, fpuIsland);	// SR.FD
			// a linked exit from a block that checked it and changes no SR enters past it (linkedEntry);
			// not past the code check, which every entry makes
			if (!force_checks)
				block->fpuCheckSize = (u32)GetBuffer()->GetCursorOffset();
		}
	}

	// Deadcast: where CheckBlock's checks go when they fail, at the end of the block, gone around
	void genBlockChecksFailed()
	{
		if (timesliceOver.IsLinked() || timesliceIsland != nullptr)
		{
			// the scheduler's turn (arm64_intc_sched), its new count in w1 (in w7 when pinned), then back
			Bind(&timesliceOver);
			Mov(w0, block->vaddr);
			GenCall(arm64_intc_sched);
			if (!pinnedRegs)
				Mov(w1, w0);
			B(&cyclesRemaining);
		}
		if (pcCheckFailed.IsLinked())
		{
			// the context's pc for rdv_BlockCheckFail, which compiles there
			Bind(&pcCheckFailed);
			Str(w29, sh4_context_mem_operand(&sh4ctx.pc));
			Mov(w0, block->addr);
			GenBranch(blockCheckFail);
		}
		if (fpuDisabled.IsLinked() || fpuIsland != nullptr)
		{
			Bind(&fpuDisabled);
			// raises the exception, as SR.FD is set
			Mov(w0, block->vaddr);
			GenBranch(checkBlockFpu);
		}
		// (nothing falls through to here: each path above branches away)
	}

	void shil_param_to_host_reg(const shil_param& param, const Register& reg)
	{
		if (param.is_imm())
		{
			Mov(reg, param._imm);
		}
		else if (param.is_reg())
		{
			if (param.is_r64f() && !regalloc.IsAllocf(param))
			{
				Ldr(reg, sh4_context_mem_operand(param._reg));
			}
			else if (param.is_r32f() || param.is_r64f())
			{
				if (regalloc.IsAllocf(param))
					Fmov(reg.W(), regalloc.MapVRegister(param, 0));
				else
					Ldr(reg.W(), sh4_context_mem_operand(param._reg));
				if (param.is_r64f())
				{
					Fmov(w17, regalloc.MapVRegister(param, 1));
					Bfm(reg, x17, 32, 31);
				}
			}
			else
			{
				if (regalloc.IsAllocg(param))
					Mov(reg.W(), regalloc.MapRegister(param));
				else
					Ldr(reg.W(), sh4_context_mem_operand(param._reg));
			}
		}
		else
		{
			verify(param.is_null());
		}
	}

	void host_reg_to_shil_param(const shil_param& param, const CPURegister& reg)
	{
		if (reg.Is64Bits())
		{
			if (regalloc.IsAllocf(param))
			{
				verify(param.count() == 2);
				Fmov(regalloc.MapVRegister(param, 0), reg.W());
				Lsr(reg.X(), reg.X(), 32);
				Fmov(regalloc.MapVRegister(param, 1), reg.W());
			}
			else
			{
				Str((const Register&)reg, sh4_context_mem_operand(param._reg));
			}
		}
		else if (regalloc.IsAllocg(param))
		{
			if (reg.IsRegister())
				Mov(regalloc.MapRegister(param), (const Register&)reg);
			else
				Fmov(regalloc.MapRegister(param), (const VRegister&)reg);
		}
		else if (regalloc.IsAllocf(param))
		{
			if (reg.IsVRegister())
				Fmov(regalloc.MapVRegister(param), (const VRegister&)reg);
			else
				Fmov(regalloc.MapVRegister(param), (const Register&)reg);
		}
		else
		{
			Str(reg, sh4_context_mem_operand(param._reg));
		}
	}

	struct CC_PS
	{
		CanonicalParamType type;
		const shil_param *prm;
	};
	std::vector<CC_PS> CC_pars;
	std::vector<const WRegister*> call_regs;
	std::vector<const XRegister*> call_regs64;
	std::vector<const VRegister*> call_fregs;
	Arm64RegAlloc regalloc;
	RuntimeBlockInfo* block = NULL;
	Label pcCheckFailed;	// CheckBlock's, out of line (genBlockChecksFailed)
	Label fpuDisabled;
	Label timesliceOver;	// compileBlock's, the same
	// Deadcast: branches to them, as they are out of a tbnz's reach (genRareBranch): in the code buffer's islands, else after the exit
	u32 *fpuIsland = nullptr, *timesliceIsland = nullptr;
	Label fpuDisabledNear, timesliceNear;
	Label dynamicExitSlow, interruptPending;	// Deadcast: genExit's, out of line
	u32 hotSize = 0;		// Deadcast: the block's code but for what rarely runs (goToColdCode)
	Label cyclesRemaining;
	// Deadcast: while the main loop is generated, its thunks, generated at its end (GenMainloop)
	struct PendingThunk
	{
		uintptr_t function = 0;
		Label label;
	};
	std::list<PendingThunk> *pendingThunks = nullptr;
	Label *pendingCallThunk = nullptr;
	bool inThunk = false;
	const int read_memory_rewrite_size = 5;	// ubfx, add, ldr for fast access. calling a handler can use more than 3 depending on offset
	const int write_memory_rewrite_size = 5; // ubfx, add, str
	// Deadcast: the compact accesses (compactMemAccess): ubfx, add, load; ubfx, add, store, nop
	static constexpr int compact_read_size = 3;
	static constexpr int compact_write_size = 4;
	Sh4Context& sh4ctx;
	Sh4CodeBuffer& codeBuffer;
};

class Arm64Dynarec : public Sh4Dynarec
{
public:
	Arm64Dynarec() {
		sh4Dynarec = this;
	}

	void init(Sh4Context& sh4ctx, Sh4CodeBuffer& codeBuffer) override
	{
		INFO_LOG(DYNAREC, "Initializing the ARM64 dynarec");
		this->sh4ctx = &sh4ctx;
		this->codeBuffer = &codeBuffer;
	}

	void reset() override
	{
		unwinder.clear();
		::mainloop = nullptr;

		if (sh4ctx->CpuRunning)
		{
			// Force the dynarec out of mainloop() to regenerate it
			sh4ctx->CpuRunning = 0;
			restarting = true;
		}
		else
			generate_mainloop();
	}

	void mainloop(void* v_cntx) override
	{
		try {
			do {
				restarting = false;
				generate_mainloop();
				sqTaRegionsUpdate();

				::mainloop(v_cntx);
				if (restarting && !emu.restartCpu())
					restarting = false;
			} while (restarting);
		} catch (const SH4ThrownException&) {
			ERROR_LOG(DYNAREC, "SH4ThrownException in mainloop");
			throw FlycastException("Fatal: Unhandled SH4 exception");
		}
	}

	void compile(RuntimeBlockInfo* block, bool smc_checks, bool optimise) override
	{
		codeBuffer->prepare((u32)block->oplist.size());

		compiler = new Arm64Assembler(*sh4ctx, *codeBuffer);

		compiler->compileBlock(block, smc_checks, optimise);

		delete compiler;
		compiler = nullptr;
	}

	void canonStart(const shil_opcode *op) override
	{
		compiler->canonStart(op);
	}

	void canonParam(const shil_opcode *op, const shil_param *par, CanonicalParamType tp) override
	{
		compiler->canonParam(*op, par, tp);
	}

	void canonCall(const shil_opcode *op, void *function) override
	{
		compiler->canonCall(op, function);
	}

	void canonFinish(const shil_opcode *op) override {
	}

	void generate_mainloop()
	{
		if (::mainloop != nullptr)
			return;
		jitWriteProtect(*codeBuffer, false);
		compiler = new Arm64Assembler(*sh4ctx, *codeBuffer);

		compiler->GenMainloop();

		delete compiler;
		compiler = nullptr;
		jitWriteProtect(*codeBuffer, true);
	}

	RuntimeBlockInfo* allocateBlock() override
	{
		generate_mainloop();
		return new DynaRBI(*sh4ctx, *codeBuffer);
	}

	void handleException(host_context_t &context) override
	{
		context.pc = (uintptr_t)::handleException;
	}

	// Deadcast: an access through the window (genMmuAccess): ldr/str [x27, wN, uxtw], or an FP pair's ldp/stp s, s, [x3]
	static bool isWindowPair(u32 op) {
		return (op & 0xFFBF83E0) == 0x2D000060;
	}
	static bool isWindowAccess(u32 op) {
		return ((op & 0x3B200C00) == 0x38200800 && ((op >> 13) & 7) == 2 && ((op >> 5) & 31) == 27) || isWindowPair(op);
	}

	bool inCodeBuffer(const u32 *code_ptr) const {
		return (u8 *)code_ptr >= (u8 *)codeBuffer->getBase() && (u8 *)code_ptr < (u8 *)codeBuffer->getBase() + codeBuffer->getSize();
	}

	// Deadcast: a store that faulted on a store queue's address, or a load on a timer's count: remembered, and the block
	// thrown away to be compiled again with it inline. Always, not only the first time: another block with the same SH4
	// code may have been compiled before that was known. With it inline, neither faults.
	static void learnSite(bool write, u32 armOp, u32 address, u32 site, RuntimeBlockInfo *block)
	{
		if (write && (isWindowPair(armOp) || (armOp >> 30) >= 2) && (address >> 26) == 0x38)
			sqStoreSites.insert(site);
		else if ((armOp & 0xFFE00C00) == 0xB8600800 && (!mmu_enabled() || address >= 0xE0000000) && tmuChannel(address) >= 0)
			tmuReadSites.emplace(site, address);
		else
			return;
		if (block != nullptr)
			bm_DiscardBlock(block);
	}

	// Deadcast: without the MMU, an access through the window to what it does not map, or a store there to protected
	// code: to its stub, for good. A store to the store queues or a read of a timer's count is learnt, and its block
	// compiled again with it inline (sqStoreSites, tmuReadSites).
	void windowAccessToStub(host_context_t &context, void *faultAddress, u32 *code_ptr)
	{
		const u32 armv8_op = *code_ptr;
		RuntimeBlockInfoPtr block = bm_GetBlock((void *)context.pc);
		// a block thrown away to be compiled again still runs to its end
		const bool live = block != nullptr;
		if (!live)
			block = bm_GetStaleBlock((void *)context.pc);
		verify(block != nullptr);
		const u32 offset = (u32)((u8 *)code_ptr - (u8 *)block->code);
		u32 *stub = nullptr;
		u32 site = 0;
		for (size_t i = 0; i < block->mmuStubs.size(); i++)
			if (block->mmuStubs[i].first == offset)
			{
				stub = (u32 *)((u8 *)block->code + block->mmuStubs[i].second);
				site = block->mmuSites[i];
			}
		verify(stub != nullptr);
		*code_ptr = 0x14000000 | ((u32)(stub - code_ptr) & 0x3FFFFFF);
		virtmem::flush_cache(CC_RW2RX(code_ptr), CC_RW2RX(code_ptr + 1), code_ptr, code_ptr + 1);
		context.pc = (uintptr_t)CC_RW2RX(stub);
		const u32 guest = (u32)((u8 *)faultAddress - addrspace::window);
		learnSite(((armv8_op >> 22) & 3) == 0, armv8_op, guest, site, live ? block.get() : nullptr);
	}

	bool storeToStub(host_context_t &context, void *faultAddress) override
	{
		if (codeBuffer == nullptr || mmu_enabled() || addrspace::windowToMap(faultAddress) == nullptr)
			return false;
		u32 *code_ptr = (u32 *)CC_RX2RW(context.pc);
		if (!inCodeBuffer(code_ptr) || !isWindowAccess(*code_ptr) || ((*code_ptr >> 22) & 3) != 0)
			return false;
		jitWriteProtect(*codeBuffer, false);
		windowAccessToStub(context, faultAddress, code_ptr);
		jitWriteProtect(*codeBuffer, true);
		return true;
	}

	bool rewrite(host_context_t &context, void *faultAddress) override
	{
		constexpr u32 STR_LDR_MASK = 0xFFE0EC00;

		static const u32 armv8_mem_ops[] = {
				0x38E06800,		// Ldrsb
				0x78E06800,		// Ldrsh
				0xB8606800,		// Ldr w
				0xF8606800,		// Ldr x
				0x38206800,		// Strb
				0x78206800,		// Strh
				0xB8206800,		// Str w
				0xF8206800,		// Str x
				0xBC606800,		// Ldr s (Deadcast: compact accesses load and store float registers)
				0xBC206800,		// Str s
		};
		static const bool read_ops[] = {
				true,
				true,
				true,
				true,
				false,
				false,
				false,
				false,
				true,
				false,
		};
		static const u32 op_sizes[] = {
				1,
				2,
				4,
				8,
				1,
				2,
				4,
				8,
				4,
				4,
		};

		if (codeBuffer == nullptr)
			// init() not called yet
			return false;
		//LOGI("Sh4Dynarec::rewrite pc %zx\n", context.pc);
		u32 *code_ptr = (u32 *)CC_RX2RW(context.pc);
		if (!inCodeBuffer(code_ptr))
			return false;
		jitWriteProtect(*codeBuffer, false);
		u32 armv8_op = *code_ptr;
		// Deadcast: under the MMU, an access through the window, ldr/str [x27, wN, uxtw] (genMmuAccess):
		// RAM is mapped there, a store to a page whose code is protected unprotects it, and anything
		// else goes to the access's stub, for good if it is not RAM (the patched access branches
		// there), this once if translating raises an exception (the stub then raises it).
		u32 vaddr;
		if (isWindowAccess(armv8_op) && !mmu_enabled() && addrspace::windowToMap(faultAddress) != nullptr)
		{
			windowAccessToStub(context, faultAddress, code_ptr);
			jitWriteProtect(*codeBuffer, true);
			return true;
		}
		if (isWindowAccess(armv8_op) && mmu_enabled() && mmuwin::inWindow(faultAddress, vaddr))
		{
			const bool write = ((armv8_op >> 22) & 3) == 0;
			u32 paddr;
			const MmuError err = write ? mmu_data_translation<MMU_TT_DWRITE>(vaddr, paddr)
					: mmu_data_translation<MMU_TT_DREAD>(vaddr, paddr);
			if (err == MmuError::NONE && isRam(paddr))
			{
				if (!mmuwin::isMapped(vaddr))
					mmuwin::mapPage(vaddr, paddr);
				else if (write)
					bm_RamWriteAccess(paddr & RAM_MASK);
				jitWriteProtect(*codeBuffer, true);
				return true;
			}
			RuntimeBlockInfoPtr block = bm_GetBlock((void *)context.pc);
			// a block thrown away to be compiled again still runs to its end
			const bool live = block != nullptr;
			if (!live)
				block = bm_GetStaleBlock((void *)context.pc);
			verify(block != nullptr);
			const u32 offset = (u32)((u8 *)code_ptr - (u8 *)block->code);
			u32 *stub = nullptr;
			u32 site = 0;
			for (size_t i = 0; i < block->mmuStubs.size(); i++)
				if (block->mmuStubs[i].first == offset)
				{
					stub = (u32 *)((u8 *)block->code + block->mmuStubs[i].second);
					site = block->mmuSites[i];
				}
			verify(stub != nullptr);
			if (err == MmuError::NONE)
			{
				*code_ptr = 0x14000000 | ((u32)(stub - code_ptr) & 0x3FFFFFF);
				virtmem::flush_cache(CC_RW2RX(code_ptr), CC_RW2RX(code_ptr + 1), code_ptr, code_ptr + 1);
				// Deadcast: as without the MMU, a store to the store queues (P4, untranslated) and a read of a timer's
				// count by its P4 address are learnt, the block compiled again with them inline
				learnSite(write, armv8_op, vaddr, site, live ? block.get() : nullptr);
			}
			context.pc = (uintptr_t)CC_RW2RX(stub);
			jitWriteProtect(*codeBuffer, true);
			return true;
		}
		bool is_read = false;
		bool is_fp = false;
		u32 size = 0;
		bool found = false;
		u32 masked = armv8_op & STR_LDR_MASK;
		for (u32 i = 0; i < std::size(armv8_mem_ops); i++)
		{
			if (masked == armv8_mem_ops[i])
			{
				size = op_sizes[i];
				is_read = read_ops[i];
				is_fp = i >= 8;
				found = true;
				break;
			}
		}
		verify(found);

		// Skip the preceding ops (add, ubfx)
		// (the compact accesses without the MMU have no add: the ubfx is right before the access)
		const bool ubfxBefore = (code_ptr[-1] & 0xFFC00000) == 0xD3400000;
		u32 *code_rewrite = ubfxBefore ? code_ptr - 1 : code_ptr - 2;
		// Deadcast: the address is in the register the ubfx takes it from, the data in the load's or
		// store's (GenReadMemory, GenWriteMemory): the old accesses have them in w0 and w0/w1
		const u32 addrReg = (code_rewrite[0] >> 5) & 31;
		const u32 dataReg = armv8_op & 31;
		const bool storeQueue = (context.x[addrReg] >> 26) == 0x38;
		Arm64Assembler *assembler = new Arm64Assembler(*sh4ctx, *codeBuffer, code_rewrite);
		assembler->GenMemoryRewrite(is_read, size, is_fp, addrReg, dataReg, storeQueue);
		assembler->Finalize(true);
		delete assembler;
		context.pc = (uintptr_t)CC_RW2RX(code_rewrite);
		jitWriteProtect(*codeBuffer, true);

		return true;
	}

private:
	Arm64Assembler* compiler = nullptr;
	bool restarting = false;
	Sh4Context *sh4ctx = nullptr;
	Sh4CodeBuffer *codeBuffer = nullptr;
};

static Arm64Dynarec instance;

u32 DynaRBI::Relink()
{
#ifndef NO_BLOCK_LINKING
	u32 *exit = (u32 *)((u8 *)code + relink_offset);
	if (knownExits(this) != 0)
	{
		jitWriteProtect(codeBuffer, false);
		writeExits(this, sh4ctx);
		flushCode(exit, exit + knownExits(this));
		u32 *away = (u32 *)((u8 *)code + exitAway);
		flushCode(away, away + knownExits(this) * exitAwaySize);
		jitWriteProtect(codeBuffer, true);
	}
	else if (!sh4ctx.CpuRunning)
	{
		// Deadcast: the CPU stopping, the cache emptied (bm_ResetCache): out through the main loop
		jitWriteProtect(codeBuffer, false);
		*exit = branchTo(exit, arm64_no_update);
		flushCode(exit, exit + 1);
		jitWriteProtect(codeBuffer, true);
	}
#endif
	return 0;
}

void Arm64RegAlloc::Preload(u32 reg, eReg nreg)
{
	assembler->Ldr(Register(nreg, 32), assembler->sh4_context_mem_operand((Sh4RegType)reg));
}
void Arm64RegAlloc::Writeback(u32 reg, eReg nreg)
{
	assembler->Str(Register(nreg, 32), assembler->sh4_context_mem_operand((Sh4RegType)reg));
}
void Arm64RegAlloc::Preload_FPU(u32 reg, eFReg nreg)
{
	assembler->Ldr(VRegister(nreg, 32), assembler->sh4_context_mem_operand((Sh4RegType)reg));
}
void Arm64RegAlloc::Writeback_FPU(u32 reg, eFReg nreg)
{
	assembler->Str(VRegister(nreg, 32), assembler->sh4_context_mem_operand((Sh4RegType)reg));
}
#endif	// FEAT_SHREC == DYNAREC_JIT
