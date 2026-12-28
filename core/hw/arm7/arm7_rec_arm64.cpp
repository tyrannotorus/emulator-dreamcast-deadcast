// From Flycast, changed for Deadcast by tyrannotorus since 2026-10-31: https://github.com/tyrannotorus/emulator-dreamcast-deadcast
// Changes: Copyright 2026 tyrannotorus
/*
	Copyright 2020 flyinghead

	This file is part of flycast.

    flycast is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    flycast is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with flycast.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "build.h"

#if	HOST_CPU == CPU_ARM64 && FEAT_AREC != DYNAREC_NONE

#include <functional>
#include <list>
#include "arm7_rec.h"
#include "arm_mem.h"
#include <aarch64/macro-assembler-aarch64.h>
using namespace vixl::aarch64;
#include "rec-ARM64/arm64_unwind.h"
#include "oslib/virtmem.h"

namespace aica
{

namespace arm
{

static void (*arm_dispatch)();	// Not an executable address

class Arm7Compiler;

#define MAX_REGS 8

static Arm64UnwindInfo unwinder;

#ifdef TARGET_IPHONE
static void JITWriteProtect(bool enable)
{
    if (enable)
    	virtmem::region_set_exec(recompiler::ICache, recompiler::ICacheSize);
    else
    	virtmem::region_unlock(recompiler::ICache, recompiler::ICacheSize);
}
#endif

class AArch64ArmRegAlloc : public ArmRegAlloc<MAX_REGS, AArch64ArmRegAlloc>
{
	Arm7Compiler& assembler;

	void LoadReg(int host_reg, Arm7Reg armreg);
	void StoreReg(int host_reg, Arm7Reg armreg);

	static const WRegister& getReg(int i)
	{
		static const WRegister regs[] = {
				(WRegister)w19, (WRegister)w20, (WRegister)w21, (WRegister)w22,
				(WRegister)w23, (WRegister)w24, (WRegister)w25, (WRegister)w27
		};
		static_assert(MAX_REGS == std::size(regs), "MAX_REGS == std::size(regs)");
		verify(i >= 0 && (u32)i < std::size(regs));
		return regs[i];
	}

public:
	AArch64ArmRegAlloc(Arm7Compiler& assembler, const std::vector<ArmOp>& block_ops)
		: ArmRegAlloc<MAX_REGS, AArch64ArmRegAlloc>(block_ops), assembler(assembler) {}

	const WRegister& map(Arm7Reg r)
	{
		int i = ArmRegAlloc<MAX_REGS, AArch64ArmRegAlloc>::map(r);
		return getReg(i);
	}

	friend class ArmRegAlloc<MAX_REGS, AArch64ArmRegAlloc>;
};

static MemOperand arm_reg_operand(Arm7Reg reg)
{
	return MemOperand(x28, (u8*)&arm_Reg[reg].I - (u8*)&arm_Reg[0].I);
}

class Arm7Compiler : public MacroAssembler
{
	AArch64ArmRegAlloc *regalloc = nullptr;

	static const u32 C_FLAG = 1 << 29;
	static const u32 V_FLAG = 1 << 28;

	// Deadcast: how much of the ARM7's flags NZCV holds. arm_Reg has them all, unless NZCV does and they changed since.
	enum class Flags { None, NZ, All };
	Flags flags = Flags::None;
	bool flagsChanged = false;
	bool carryOut = false;	// getOperand's

	void loadFlags(Flags needed)
	{
		if (flags >= needed)
			return;
		Ldr(w0, arm_reg_operand(RN_PSR_FLAGS));
		Msr(NZCV, x0);
		flags = Flags::All;
	}

	void saveFlags()
	{
		if (!flagsChanged)
			return;
		Mrs(x0, NZCV);
		Str(w0, arm_reg_operand(RN_PSR_FLAGS));
		flagsChanged = false;
	}

	static Flags flagsOf(ArmOp::Condition cc)
	{
		switch (cc)
		{
		case ArmOp::AL:
			return Flags::None;
		case ArmOp::EQ: case ArmOp::NE: case ArmOp::MI: case ArmOp::PL:
			return Flags::NZ;
		default:
			return Flags::All;
		}
	}

	static bool readsCarry(const ArmOp& op)
	{
		if (op.op_type == ArmOp::ADC || op.op_type == ArmOp::SBC || op.op_type == ArmOp::RSC)
			return true;
		for (const ArmOp::Operand& arg : op.arg)
			if (!arg.isNone() && arg.shift_imm && arg.shift_type == ArmOp::RRX && arg.shift_value == 0)
				return true;
		return false;
	}

	// whether it leaves V alone, and C unless its operand is shifted
	static bool setsOnlyNZ(const ArmOp& op) {
		return op.isLogicalOp() || op.op_type == ArmOp::MUL || op.op_type == ArmOp::MLA;
	}

	static Condition unless(ArmOp::Condition cc)
	{
		verify(cc <= ArmOp::LE);
		return (Condition)((u32)cc ^ 1);
	}

	void jump(const void *target)
	{
		Label label;
		BindToOffset(&label, (uintptr_t)target - GetBuffer()->GetStartAddress<uintptr_t>());
		B(&label);
	}

	void call(void *loc)
	{
        ptrdiff_t offset = reinterpret_cast<uintptr_t>(loc) - reinterpret_cast<uintptr_t>(recompiler::writeToExec(GetBuffer()->GetStartAddress<void *>()));
		if (offset < -128 * 1024 * 1024 || offset > 128 * 1024 * 1024)
		{
			Mov(x4, reinterpret_cast<uintptr_t>(loc));
			Blr(x4);
		}
		else
		{
			Label function_label;
			BindToOffset(&function_label, offset);
			Bl(&function_label);
		}
	}

	// Deadcast: a call within a block: arm_Reg has the flags meanwhile, and NZCV again after it. Uses w1 and w3.
	template<typename Call>
	void keepingFlags(Flags held, const Call& emitCall)
	{
		if (held == Flags::All)
		{
			Mrs(x3, NZCV);
			Str(w3, arm_reg_operand(RN_PSR_FLAGS));
		}
		emitCall();
		if (held != Flags::None)
		{
			Ldr(w1, arm_reg_operand(RN_PSR_FLAGS));
			Msr(NZCV, x1);
		}
	}

	// Deadcast: accesses to anything but the sound RAM, out of line
	struct FarAccess
	{
		Label entry, back;
		Flags flags;
		std::function<void()> emitCall;
	};
	std::list<FarAccess> farAccesses;

	FarAccess& farAccess(std::function<void()> emitCall)
	{
		FarAccess& far = farAccesses.emplace_back();
		far.flags = flags;
		far.emitCall = std::move(emitCall);
		return far;
	}

	void emitFarAccesses()
	{
		for (FarAccess& far : farAccesses)
		{
			Bind(&far.entry);
			keepingFlags(far.flags, far.emitCall);
			B(&far.back);
		}
		farAccesses.clear();
	}

	Register toRegister(const ArmOp::Operand& arg, const Register& scratch)
	{
		if (arg.isReg())
			return regalloc->map(arg.getReg().armreg);
		Mov(scratch, arg.getImmediate());
		return scratch;
	}

	// Deadcast: leaves NZCV alone. Uses w0 and w13. wantCarry: the shifter's carry goes to w14, and carryOut tells so,
	// unless it is C as it was
	Operand getOperand(const ArmOp::Operand& arg, const Register& scratch, bool wantCarry = false)
	{
		if (arg.isNone())
			return Operand(0);
		if (arg.isImmediate() && !arg.isShifted())
			return Operand(arg.getImmediate());
		const Register rm = toRegister(arg, scratch);

		if (!arg.shift_imm)
		{
			// Shift by register: its low byte
			const Register& amount = regalloc->map(arg.shift_reg.armreg);
			switch (arg.shift_type)
			{
			case ArmOp::LSL:
			case ArmOp::LSR:
				Ubfx(w0, amount, 5, 3);
				if (arg.shift_type == ArmOp::LSL)
					Lsl(scratch, rm, amount);
				else
					Lsr(scratch, rm, amount);
				Sub(x0, x0, 1);
				And(scratch.X(), scratch.X(), Operand(x0, ASR, 63));	// 32 or more gives 0
				break;
			case ArmOp::ASR:
				Ubfx(w0, amount, 5, 3);
				Neg(w0, w0);
				Orr(w0, amount, Operand(w0, ASR, 31));					// 32 or more is as 31
				Asr(scratch, rm, w0);
				break;
			case ArmOp::ROR:
				Ror(scratch, rm, amount);
				break;
			default:
				die("Invalid shift");
				break;
			}
			return Operand(scratch);
		}

		const u32 amount = arg.shift_value;
		if (arg.shift_type == ArmOp::LSL && amount == 0)
			return Operand(rm);
		if (wantCarry)
			carryOut = true;
		if (amount != 0)
		{
			if (wantCarry)
				Ubfx(w14, rm, arg.shift_type == ArmOp::LSL ? 32 - amount : amount - 1, 1);
			if (arg.shift_type != ArmOp::ROR)
				return Operand(rm, (Shift)arg.shift_type, amount);
			Ror(scratch, rm, amount);
			return Operand(scratch);
		}
		switch (arg.shift_type)
		{
		case ArmOp::LSR:	// by 32
			if (wantCarry)
				Lsr(w14, rm, 31);
			Mov(scratch, 0);
			return Operand(scratch);
		case ArmOp::ASR:	// by 32
			if (wantCarry)
				Lsr(w14, rm, 31);
			return Operand(rm, ASR, 31);
		case ArmOp::RRX:
			Cset(w13, cs);
			if (wantCarry)
				And(w14, rm, 1);
			Extr(scratch, w13, rm, 1);
			return Operand(scratch);
		default:
			die("Invalid shift");
			return Operand(0);
		}
	}

	// Deadcast: N and Z are set by emitOp, which leaves C and V clear; those are as they were, but for C if carry is not
	// negative (its value) or carryOut is set
	template<typename EmitOp>
	void settingOnlyNZ(int carry, const EmitOp& emitOp)
	{
		if (flagsChanged)
			Mrs(x0, NZCV);
		else
			Ldr(w0, arm_reg_operand(RN_PSR_FLAGS));
		emitOp();
		Mrs(x1, NZCV);
		if (carry < 0 && carryOut)
			Bfi(w0, w14, 29, 1);
		And(w0, w0, carry < 0 ? C_FLAG | V_FLAG : V_FLAG);
		Orr(w1, w1, w0);
		if (carry > 0)
			Orr(w1, w1, C_FLAG);
		Str(w1, arm_reg_operand(RN_PSR_FLAGS));
		flags = Flags::NZ;
		flagsChanged = false;
	}

	void emitDataProcOp(const ArmOp& op)
	{
		const bool set = op.flags & ArmOp::OP_SETS_FLAGS;
		const bool logical = op.isLogicalOp();
		const bool unary = op.op_type == ArmOp::MOV || op.op_type == ArmOp::MVN;
		const ArmOp::Operand& last = op.arg[unary ? 0 : 1];

		Register rn;
		if (!unary)
			rn = toRegister(op.arg[0], w1);
		carryOut = false;
		const Operand op2 = getOperand(last, w2, logical && set);
		Register rd = wzr;
		if (op.rd.isReg())
			rd = regalloc->map(op.rd.getReg().armreg);
		// a reversed subtraction's
		const auto op2Register = [&]() -> Register {
			if (op2.IsPlainRegister())
				return op2.GetRegister();
			if (op2.IsImmediate() && op2.GetImmediate() == 0)
				return wzr;
			Mov(w2, op2);
			return w2;
		};

		if (logical && set)
		{
			// When an Operand2 constant is used with the instructions MOVS, MVNS, ANDS, ORRS, ORNS, EORS, BICS, TEQ or TST,
			// the carry flag is updated to bit[31] of the constant,
			// if the constant is greater than 255 and can be produced by shifting an 8-bit value.
			const int carry = op2.IsImmediate() && (u32)op2.GetImmediate() > 255 ? (u32)op2.GetImmediate() >> 31 : -1;
			settingOnlyNZ(carry, [&]() {
				switch (op.op_type)
				{
				case ArmOp::AND:
				case ArmOp::TST:
					Ands(rd, rn, op2);
					break;
				case ArmOp::BIC:
					Bics(rd, rn, op2);
					break;
				case ArmOp::EOR:
					Eor(rd, rn, op2);
					Tst(rd, rd);
					break;
				case ArmOp::TEQ:
					Eor(w2, rn, op2);
					Tst(w2, w2);
					break;
				case ArmOp::ORR:
					Orr(rd, rn, op2);
					Tst(rd, rd);
					break;
				case ArmOp::MOV:
					if (op2.IsImmediate())
					{
						Mov(rd, op2);
						Tst(rd, rd);
					}
					else
						Adds(rd, wzr, op2);
					break;
				case ArmOp::MVN:
					Mvn(rd, op2);
					Tst(rd, rd);
					break;
				default:
					die("invalid op");
					break;
				}
			});
			return;
		}

		switch (op.op_type)
		{
		case ArmOp::AND:
			And(rd, rn, op2);
			break;
		case ArmOp::EOR:
			Eor(rd, rn, op2);
			break;
		case ArmOp::ORR:
			Orr(rd, rn, op2);
			break;
		case ArmOp::BIC:
			Bic(rd, rn, op2);
			break;
		case ArmOp::MOV:
			Mov(rd, op2);
			break;
		case ArmOp::MVN:
			Mvn(rd, op2);
			break;
		case ArmOp::SUB:
			if (set)
				Subs(rd, rn, op2);
			else
				Sub(rd, rn, op2);
			break;
		case ArmOp::RSB:
			if (set)
				Subs(rd, op2Register(), rn);
			else
				Sub(rd, op2Register(), rn);
			break;
		case ArmOp::ADD:
			if (set)
				Adds(rd, rn, op2);
			else
				Add(rd, rn, op2);
			break;
		case ArmOp::ADC:
			if (set)
				Adcs(rd, rn, op2);
			else
				Adc(rd, rn, op2);
			break;
		case ArmOp::SBC:
			if (set)
				Sbcs(rd, rn, op2);
			else
				Sbc(rd, rn, op2);
			break;
		case ArmOp::RSC:
			if (set)
				Sbcs(rd, op2Register(), rn);
			else
				Sbc(rd, op2Register(), rn);
			break;
		case ArmOp::CMP:
			Cmp(rn, op2);
			break;
		case ArmOp::CMN:
			Cmn(rn, op2);
			break;
		default:
			die("invalid op");
			break;
		}
		if (set)
		{
			flags = Flags::All;
			flagsChanged = true;
		}
	}

	// Deadcast: more cycles spent than the block's own
	void spendCycles(u32 cycles)
	{
		Ldr(w0, arm_reg_operand(CYCL_CNT));
		Sub(w0, w0, cycles);
		Str(w0, arm_reg_operand(CYCL_CNT));
	}

	void emitMultiply(const ArmOp& op)
	{
		const bool accumulate = op.op_type == ArmOp::MLA;
		const Register rm = regalloc->map(op.arg[0].getReg().armreg);
		const Register rs = regalloc->map(op.arg[1].getReg().armreg);
		const Register rd = regalloc->map(op.rd.getReg().armreg);

		// a cycle more for each byte of rs past the first, but sign bits
		Eor(w1, rs, Operand(rs, ASR, 31));
		Orr(w1, w1, 1);
		Ldr(w0, arm_reg_operand(CYCL_CNT));
		Clz(w1, w1);
		Sub(w0, w0, accumulate ? 12 : 11);
		Add(w0, w0, Operand(w1, LSR, 3));
		Str(w0, arm_reg_operand(CYCL_CNT));

		const auto multiply = [&]() {
			if (accumulate)
				Madd(rd, rm, rs, regalloc->map(op.arg[2].getReg().armreg));
			else
				Mul(rd, rm, rs);
		};
		if (op.flags & ArmOp::OP_SETS_FLAGS)
		{
			carryOut = false;
			settingOnlyNZ(-1, [&]() {
				multiply();
				Tst(rd, rd);
			});
		}
		else
			multiply();
	}

	void emitMemOp(const ArmOp& op)
	{
		const bool load = op.op_type == ArmOp::LDR;
		void * const handler = recompiler::getMemOp(load, op.byte_xfer);
		const u32 mask = ARAM_MASK & (op.byte_xfer ? ~0 : ~3);
		// a netplay session's stores are journaled (arm_mem.h)
		const bool direct = load || !aramJournal;

		const ArmOp::Operand& offset = op.arg[1];
		const bool hasOffset = op.pre_index && !offset.isNone() && !(offset.isImmediate() && offset.getImmediate() == 0);
		if (op.arg[0].isImmediate() && !hasOffset)
		{
			const u32 address = op.arg[0].getImmediate();
			const Register data = toRegister(load ? op.rd : op.arg[2], w1);
			const MemOperand ram(x29, address & mask);
			if (!direct || (address & 0x800000) != 0)
				keepingFlags(flags, [&]() {
					if (!load)
						Mov(w1, data);
					Mov(w0, address);
					call(handler);
					if (load)
						Mov(data, w0);
				});
			else if (!load && op.byte_xfer)
				Strb(data, ram);
			else if (!load)
				Str(data, ram);
			else if (op.byte_xfer)
				Ldrb(data, ram);
			else
			{
				Ldr(data, ram);
				if ((address & 3) != 0)
					Ror(data, data, (address & 3) * 8);
			}
			return;
		}

		Register address = toRegister(op.arg[0], w2);
		if (hasOffset)
		{
			const Operand by = getOperand(offset, w1);
			if (op.add_offset)
				Add(w2, address, by);
			else
				Sub(w2, address, by);
			address = w2;
		}
		const Register data = toRegister(load ? op.rd : op.arg[2], w1);
		const auto callHandler = [=]() {
			if (!load)
				Mov(w1, data);
			Mov(w0, address);
			call(handler);
			if (load)
				Mov(data, w0);
		};
		if (!direct)
		{
			keepingFlags(flags, callHandler);
			return;
		}
		// Deadcast: the sound RAM in line
		FarAccess& far = farAccess(callHandler);
		Tbnz(address, 23, &far.entry);
		And(w3, address, mask);
		const MemOperand ram(x29, x3);
		if (!load && op.byte_xfer)
			Strb(data, ram);
		else if (!load)
			Str(data, ram);
		else if (op.byte_xfer)
			Ldrb(data, ram);
		else
		{
			// not on 4 bytes: turned
			Lsl(w1, address, 3);
			Ldr(w0, ram);
			Ror(data, w0, w1);
		}
		Bind(&far.back);
	}

	// Deadcast: LDM and STM, between arm_Reg and the sound RAM
	void emitBlockTransfer(const ArmOp& op)
	{
		const bool load = op.op_type == ArmOp::LDM;
		const u32 opcode = op.arg[0].getImmediate();
		const u32 pc = op.arg[1].getImmediate();
		const u32 list = opcode & 0xffff;
		const int count = __builtin_popcount(list);
		const Arm7Reg base = (Arm7Reg)((opcode >> 16) & 15);
		const bool baseInList = list & (1 << base);
		const bool writeBack = (opcode & (1 << 21)) != 0 && !(load && baseInList);
		const bool up = opcode & (1 << 23);
		const bool before = opcode & (1 << 24);

		const auto interpret = [=]() {
			Mov(w0, pc + 8);
			Str(w0, arm_reg_operand(RN_PC));
			Mov(w0, opcode);
			call((void *)recompiler::interpret);
		};
		if (!load && aramJournal)
		{
			keepingFlags(flags, interpret);
			return;
		}

		FarAccess& far = farAccess(interpret);
		Ldr(w1, arm_reg_operand(base));
		Add(w2, w1, (up ? 0 : -4 * count) + (up == before ? 4 : 0));	// the lowest address
		Tbnz(w2, 23, &far.entry);
		And(w3, w2, ARAM_MASK & ~3);
		Add(w0, w3, 4 * (count - 1));
		Tbnz(w0, __builtin_ctz(ARAM_SIZE), &far.entry);				// past the end
		Add(x3, x29, x3);
		if (writeBack)
			Add(w1, w1, up ? 4 * count : -4 * count);
		// the first register is stored before the base changes
		const bool writeBackFirst = writeBack && !load && baseInList && (list & ((1 << base) - 1)) != 0;
		if (writeBackFirst)
			Str(w1, arm_reg_operand(base));

		int offset = 0;
		for (int reg = 0; reg < 15; )
		{
			if ((list & (1 << reg)) == 0)
			{
				reg++;
				continue;
			}
			int run = 1;
			while (run < 4 && reg + run < 15 && (list & (1 << (reg + run))) != 0)
				run++;
			if (run == 3)
				run = 2;
			const CPURegister through = run == 4 ? CPURegister(q0) : run == 2 ? CPURegister(d0) : CPURegister(w0);
			const MemOperand ram(x3, offset);
			const MemOperand registers = arm_reg_operand((Arm7Reg)reg);
			Ldr(through, load ? ram : registers);
			Str(through, load ? registers : ram);
			offset += run * 4;
			reg += run;
		}
		if (list & 0x8000)
		{
			if (load)
			{
				Ldr(w0, MemOperand(x3, offset));
				Str(w0, arm_reg_operand(R15_ARM_NEXT));
			}
			else
			{
				Mov(w0, pc + 12);
				Str(w0, MemOperand(x3, offset));
			}
		}
		if (writeBack && !writeBackFirst)
			Str(w1, arm_reg_operand(base));
		spendCycles(8 + 2 * count + (load && (list & 0x8000) != 0 ? 1 : 0));
		Bind(&far.back);
	}

	void emitBranch(const ArmOp& op)
	{
		if (op.arg[0].isImmediate())
			Mov(w0, op.arg[0].getImmediate());
		else
			And(w0, regalloc->map(op.arg[0].getReg().armreg), 0xfffffffc);
		Str(w0, arm_reg_operand(R15_ARM_NEXT));
	}

	void emitMRS(const ArmOp& op)
	{
		call((void*)CPUUpdateCPSR);

		if (op.spsr)
			Ldr(regalloc->map(op.rd.getReg().armreg), arm_reg_operand(RN_SPSR));
		else
			Ldr(regalloc->map(op.rd.getReg().armreg), arm_reg_operand(RN_CPSR));
	}

	void emitMSR(const ArmOp& op)
	{
		if (op.arg[0].isImmediate())
			Mov(w0, op.arg[0].getImmediate());
		else
			Mov(w0, regalloc->map(op.arg[0].getReg().armreg));
		Mov(w1, op.psrMask);
		if (op.spsr)
			call((void*)recompiler::MSR_do<1>);
		else
			call((void*)recompiler::MSR_do<0>);
	}

	void emitFallback(const ArmOp& op)
	{
		Mov(w0, op.arg[0].getImmediate());
		call((void*)recompiler::interpret);
	}

	// Deadcast: straight on to the next block, unless there is an interrupt or no cycle left: the dispatcher's
	void emitExit()
	{
		Label dispatch;
		Ldp(w1, w3, arm_reg_operand(INTR_PEND));	// and CYCL_CNT
		Ldr(w0, arm_reg_operand(R15_ARM_NEXT));
		Orr(w1, w1, Operand(w3, LSR, 31));
		Cbnz(w1, &dispatch);
		Ubfx(w2, w0, 2, 21);						// Note: assuming address space == 8 MB (23 bits)
		Ldr(x3, MemOperand(x26, x2, LSL, 3));
		Br(x3);
		Bind(&dispatch);
		jump((void *)arm_dispatch);
	}
	void emitExit(u32 pc)
	{
		static_assert(CYCL_CNT == INTR_PEND + 1);
		const u32 entry = (pc & (ARAM_SIZE_MAX - 1)) / 4;
		Label dispatch;
		Mov(w0, pc);
		Ldp(w1, w3, arm_reg_operand(INTR_PEND));
		Str(w0, arm_reg_operand(R15_ARM_NEXT));
		Orr(w1, w1, Operand(w3, LSR, 31));
		Cbnz(w1, &dispatch);
		if (recompiler::EntryPoints[entry] != arm_compilecode)
			jump(recompiler::execToWrite((void *)recompiler::EntryPoints[entry]));
		else
		{
			Ldr(x3, MemOperand(x26, entry * sizeof(void *)));
			Br(x3);
		}
		Bind(&dispatch);
		jump((void *)arm_dispatch);
	}

public:
	Arm7Compiler() : MacroAssembler((u8 *)recompiler::currentCode(), recompiler::spaceLeft()) {}

	void compile(const std::vector<ArmOp>& block_ops, u32 cycles)
	{
		JITWriteProtect(false);
		Ldr(w1, arm_reg_operand(CYCL_CNT));
		Sub(w1, w1, cycles);
		Str(w1, arm_reg_operand(CYCL_CNT));

		regalloc = new AArch64ArmRegAlloc(*this, block_ops);

		// Deadcast: where the block goes when it is known: by its last op, and if that is conditional, by the one before
		const auto setsNext = [](const ArmOp& op) {
			return op.op_type == ArmOp::MOV && op.condition == ArmOp::AL && op.rd.isReg()
					&& op.rd.getReg().armreg == R15_ARM_NEXT && op.arg[0].isImmediate() && !op.arg[0].isShifted();
		};
		size_t count = block_ops.size();
		const ArmOp *branch = nullptr;		// the last op, a jump to a known address
		const ArmOp *otherwise = nullptr;	// the op before, if the jump is conditional
		if (count >= 1 && (block_ops[count - 1].op_type == ArmOp::B || block_ops[count - 1].op_type == ArmOp::BL)
				&& block_ops[count - 1].arg[0].isImmediate())
		{
			if (block_ops[count - 1].condition == ArmOp::AL)
				branch = &block_ops[--count];
			else if (count >= 2 && setsNext(block_ops[count - 2]))
			{
				branch = &block_ops[--count];
				otherwise = &block_ops[--count];
			}
		}
		else if (count >= 1 && setsNext(block_ops[count - 1]))
			branch = &block_ops[--count];

		for (u32 i = 0; i < count; i++)
		{
			const ArmOp& op = block_ops[i];
			DEBUG_LOG(AICA_ARM, "-> %s", op.toString().c_str());

			// Deadcast: the interpreter tests the condition itself
			const bool conditional = op.condition != ArmOp::AL && op.op_type != ArmOp::FALLBACK;
			const bool set = op.flags & ArmOp::OP_SETS_FLAGS;
			const bool callsOut = op.op_type == ArmOp::MRS || op.op_type == ArmOp::MSR || op.op_type == ArmOp::FALLBACK;
			if (callsOut || (conditional && set && setsOnlyNZ(op)))
				saveFlags();
			if (readsCarry(op) || (conditional && set && !setsOnlyNZ(op)))
				loadFlags(Flags::All);
			else if (conditional)
				loadFlags(flagsOf(op.condition));

			if (op.usesAllRegs())
				regalloc->load(i);
			Label skip;
			if (conditional)
				B(&skip, unless(op.condition));
			if (!op.usesAllRegs())
				regalloc->load(i);

			if (op.op_type <= ArmOp::MVN)
				// data processing op
				emitDataProcOp(op);
			else if (op.op_type <= ArmOp::STR)
				// memory load/store
				emitMemOp(op);
			else if (op.op_type <= ArmOp::BL)
				// branch
				emitBranch(op);
			else if (op.op_type == ArmOp::MRS)
				emitMRS(op);
			else if (op.op_type == ArmOp::MSR)
				emitMSR(op);
			else if (op.op_type <= ArmOp::MLA)
				emitMultiply(op);
			else if (op.op_type <= ArmOp::STM)
				emitBlockTransfer(op);
			else if (op.op_type == ArmOp::FALLBACK)
				emitFallback(op);
			else
				die("invalid");
			if (callsOut)
				flags = Flags::None;

			regalloc->store(i);

			Bind(&skip);
		}

		saveFlags();
		if (otherwise != nullptr)
		{
			Label notTaken;
			loadFlags(flagsOf(branch->condition));
			B(&notTaken, unless(branch->condition));
			emitExit(branch->arg[0].getImmediate());
			Bind(&notTaken);
			emitExit(otherwise->arg[0].getImmediate());
		}
		else if (branch != nullptr)
			emitExit(branch->arg[0].getImmediate());
		else
			emitExit();
		emitFarAccesses();

		FinalizeCode();
		verify((size_t)GetBuffer()->GetCursorOffset() <= GetBuffer()->GetCapacity());
		virtmem::flush_cache(
				recompiler::writeToExec(GetBuffer()->GetStartAddress<void*>()), recompiler::writeToExec(GetBuffer()->GetEndAddress<void*>()),
				GetBuffer()->GetStartAddress<void*>(), GetBuffer()->GetEndAddress<void*>());
		recompiler::advance(GetBuffer()->GetSizeInBytes());

		delete regalloc;
		regalloc = nullptr;
		JITWriteProtect(true);
	}

	void generateMainLoop()
	{
		if (!recompiler::empty())
		{
			verify(arm_mainloop != nullptr);
			verify(arm_compilecode != nullptr);
			return;
		}
		JITWriteProtect(false);
		Label arm_dispatch_label;
		Label arm_dofiq;
		Label arm_exit;

		// For stack unwinding purposes, we pretend that the entire code block is a single function
		unwinder.start(GetCursorAddress<void *>());

		// arm_compilecode:
		arm_compilecode = (void (*)())recompiler::writeToExec(GetCursorAddress<void *>());
		call((void*)recompiler::compile);
		B(&arm_dispatch_label);

		// arm_mainloop(regs, entry points, sound RAM)
		arm_mainloop = (arm_mainloop_t)recompiler::writeToExec(GetCursorAddress<void *>());

		Stp(x25, x26, MemOperand(sp, -96, AddrMode::PreIndex));
		unwinder.allocStack(0, 96);
		unwinder.saveReg(0, x25, 96);
		unwinder.saveReg(0, x26, 88);
		Stp(x27, x28, MemOperand(sp, 16));
		unwinder.saveReg(0, x27, 80);
		unwinder.saveReg(0, x28, 72);
		Stp(x29, x30, MemOperand(sp, 32));
		unwinder.saveReg(0, x29, 64);
		unwinder.saveReg(0, x30, 56);
		Stp(x19, x20, MemOperand(sp, 48));
		unwinder.saveReg(0, x19, 48);
		unwinder.saveReg(0, x20, 40);
		Stp(x21, x22, MemOperand(sp, 64));
		unwinder.saveReg(0, x21, 32);
		unwinder.saveReg(0, x22, 24);
		Stp(x23, x24, MemOperand(sp, 80));
		unwinder.saveReg(0, x23, 16);
		unwinder.saveReg(0, x24, 8);

		Mov(x28, x0);		// arm7 registers
		Mov(x26, x1);		// lookup base
		Mov(x29, x2);		// sound RAM

		// arm_dispatch:
		Bind(&arm_dispatch_label);
		arm_dispatch = GetCursorAddress<void (*)()>();
		Ldr(w3, arm_reg_operand(CYCL_CNT));			// load cycle counter
		Ldp(w0, w1, arm_reg_operand(R15_ARM_NEXT));	// load Next PC, interrupt
		Tbnz(w3, 31, &arm_exit);					// exit if cycle counter negative
		Ubfx(w2, w0, 2, 21);						// w2 = pc >> 2. Note: assuming address space == 8 MB (23 bits)
		Cbnz(w1, &arm_dofiq);						// if interrupt pending, handle it

		Add(x2, x26, Operand(x2, Shift::LSL, 3));	// x2 = EntryPoints + pc << 1
		Ldr(x3, MemOperand(x2));
		Br(x3);

		// arm_dofiq:
		Bind(&arm_dofiq);
		call((void*)CPUFiq);
		B(&arm_dispatch_label);

		// arm_exit:
		Bind(&arm_exit);
		Ldp(x23, x24, MemOperand(sp, 80));
		Ldp(x21, x22, MemOperand(sp, 64));
		Ldp(x19, x20, MemOperand(sp, 48));
		Ldp(x29, x30, MemOperand(sp, 32));
		Ldp(x27, x28, MemOperand(sp, 16));
		Ldp(x25, x26, MemOperand(sp, 96, AddrMode::PostIndex));
		Ret();

		FinalizeCode();

		size_t unwindSize = unwinder.end(recompiler::spaceLeft() - 128, (ptrdiff_t)recompiler::writeToExec(nullptr));
		verify(unwindSize <= 128);

		virtmem::flush_cache(
				recompiler::writeToExec(GetBuffer()->GetStartAddress<void*>()), recompiler::writeToExec(GetBuffer()->GetEndAddress<void*>()),
				GetBuffer()->GetStartAddress<void*>(), GetBuffer()->GetEndAddress<void*>());
		recompiler::advance(GetBuffer()->GetSizeInBytes());
		JITWriteProtect(true);
	}
};

void AArch64ArmRegAlloc::LoadReg(int host_reg, Arm7Reg armreg)
{
	assembler.Ldr(getReg(host_reg), arm_reg_operand(armreg));
}

void AArch64ArmRegAlloc::StoreReg(int host_reg, Arm7Reg armreg)
{
	assembler.Str(getReg(host_reg), arm_reg_operand(armreg));
}

void arm7backend_compile(const std::vector<ArmOp>& block_ops, u32 cycles)
{
	Arm7Compiler assembler;
	assembler.compile(block_ops, cycles);
}

void arm7backend_flush()
{
	unwinder.clear();
	Arm7Compiler assembler;
	assembler.generateMainLoop();
}

} // namespace arm
} // namespace aica
#endif // ARM64
