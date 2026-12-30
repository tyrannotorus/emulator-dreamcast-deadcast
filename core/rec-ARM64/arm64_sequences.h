// Deadcast: Copyright 2026 tyrannotorus: https://github.com/tyrannotorus/emulator-dreamcast-deadcast
// The ARM64 code of SH4 operations that take more than an instruction or two, for the dynarec (rec_arm64.cpp). Written
// for the Cortex-A53 (in order, two instructions a cycle): no branch, short dependency chains. Kept apart from the
// emitter so that each can be run in vixl's simulator against the SH4's definition of it (shil_canonical.h).
// Scratch: w0-w3, w16, w17 and v0-v7, as everywhere in translated code. Destinations may be sources.
#pragma once
#include <aarch64/macro-assembler-aarch64.h>

namespace arm64seq
{
using namespace vixl::aarch64;

// shad, shld by a register: left by its low 5 bits when it is positive, else right by 32 less those (0: all 32). Both
// are the high word of a 64-bit left shift: of the value by 32 more, or of its extension to 64 bits.
inline void shiftVar(MacroAssembler& m, const Register& rd, const Register& rs1, const Register& rs2, bool arithmetic)
{
	m.Mvn(w1, Operand(rs2, ASR, 26));		// bit 5: 32 more when positive
	if (arithmetic)
		m.Sxtw(x0, rs1.W());
	else
		m.Mov(w0, rs1);
	m.Bfxil(w1, rs2, 0, 5);
	m.Lsl(x0, x0, x1);
	m.Lsr(rd.X(), x0, 32);
}

// cmp/str: 1 if any of the four bytes are equal
inline void anyByteEqual(MacroAssembler& m, const Register& rd, const Register& rs1, const Register& rs2)
{
	m.Eor(w0, rs1, rs2);
	m.Mov(w1, 0x01010101);
	m.Sub(w1, w0, w1);
	m.Bic(w1, w1, w0);
	m.Tst(w1, 0x80808080);
	m.Cset(rd, ne);
}

// ftrc: fcvtzs saturates as the SH4 does, but for a NaN
inline void floatToInt(MacroAssembler& m, const Register& rd, const VRegister& rs1)
{
	m.Fcmp(rs1, rs1);
	m.Fcvtzs(rd, rs1);
	m.Mov(w0, 0x80000000);
	m.Csel(rd, rd, w0, vc);
}

// 64 by 32 bits unsigned (rs3:rs1 / rs2): quotient and remainder. By 0: 0 and the dividend, as udiv has it
inline void divide32u(MacroAssembler& m, const Register& quo, const Register& rem, const Register& rs1, const Register& rs2,
		const Register& rs3)
{
	m.Mov(w0, rs1);
	m.Mov(w1, rs2);
	m.Bfi(x0, rs3.X(), 32, 32);
	m.Udiv(x2, x0, x1);
	m.Msub(w0, w2, w1, w0);
	m.Mov(quo, w2);
	m.Mov(rem, w0);
}

// the same, signed: the SH4's dividend and results are in one's complement
inline void divide32s(MacroAssembler& m, const Register& quo, const Register& rem, const Register& rs1, const Register& rs2,
		const Register& rs3)
{
	m.Mov(w0, rs1);
	m.Sxtw(x1, rs2.W());
	m.Bfi(x0, rs3.X(), 32, 32);
	m.Eor(w3, rs3, rs2);						// bit 31: the quotient negative
	m.And(w16, rs3, rs2);						// bit 31: both negative
	m.Add(x0, x0, Operand(x0, LSR, 63));
	m.Sdiv(x2, x0, x1);
	m.Msub(w0, w2, w1, w0);
	m.Sub(quo, w2, Operand(w3, LSR, 31));
	m.Sub(rem, w0, Operand(w16, LSR, 31));
}

// the division's last step: the remainder as the SH4 leaves it. T: the quotient's low bit, its sign in bit 31
inline void divideFixup(MacroAssembler& m, const Register& rd, const Register& a, const Register& b, const Register& t)
{
	m.Tst(t, 1);
	m.Csel(w0, b, wzr, ne);
	m.Cmp(b, 0);
	m.Cset(w1, gt);
	m.Tst(t, 0x80000000);
	m.Add(w0, a, w0);
	m.Csel(w1, w1, b, ne);
	m.Sub(rd, w0, w1);
}

// div1, one step: Q and M are bits 8 and 9 of the status register, in the context
inline void divideStep(MacroAssembler& m, const Register& rd, const Register& rdT, const Register& a, const Register& b,
		const Register& t, const MemOperand& status)
{
	m.Ldr(w0, status);
	m.Orr(w3, t, Operand(a, LSL, 1));
	m.Lsr(w2, a, 31);
	m.Eor(w1, w0, Operand(w0, LSR, 1));
	m.Ubfx(w1, w1, 8, 1);						// Q ^ M: add, else subtract
	m.Sub(w16, w1, 1);
	m.Eor(w2, w2, w1);
	m.Eor(w16, b, w16);
	m.Cmp(wzr, w1);								// the carry in: 1 to subtract
	m.Adcs(rd, w3, w16);
	m.Cset(w3, cs);
	m.Eor(w2, w2, w3);							// T
	m.Eon(w3, w2, Operand(w0, LSR, 9));			// Q = !T ^ M
	m.Mov(rdT, w2);
	m.Bfi(w0, w3, 8, 1);
	m.Str(w0, status);
}

// fipr: a0*b0 + a1*b1 + (a2*b2 + a3*b3), its vectors in four registers each (from a and b up). v1-v4 are left alone (ftrv's
// matrix)
inline void innerProduct(MacroAssembler& m, const VRegister& rd, unsigned a, unsigned b)
{
	const VRegister product[] = { s0, s5, s6, s7 };
	for (unsigned i = 0; i < 4; i++)
		m.Fmul(product[i], VRegister(a + i, 32), VRegister(b + i, 32));
	m.Fadd(s0, s0, s5);
	m.Fadd(s6, s6, s7);
	m.Fadd(rd, s0, s6);
}

// The 32 bytes of the store queues at base + line, for the stores to them that follow: their place in sq_buffer (at x28)
// to pointer. To slow unless that address is one: E0000000-E3FFFFFF, a multiple of 32 (both in one test: the bits checked
// are next to each other, round the word's ends)
inline void queueLine(MacroAssembler& m, const Register& base, int line, const Register& pointer, Label *slow)
{
	if (line != 0)
		m.Add(w3, base, line);
	m.Eor(w3, line != 0 ? w3 : base, 0xE0000000);
	m.Tst(w3, 0xFC00001F);
	m.And(pointer.W(), w3, 0x20);
	m.B(slow, ne);
	m.Add(pointer, x28, pointer);
}

// ftrv's matrix, at x28 + offset, in v1-v4
inline void loadMatrix(MacroAssembler& m, int offset)
{
	m.Ldp(q1, q2, MemOperand(x28, offset));
	m.Ldp(q3, q4, MemOperand(x28, offset + 32));
}

// ftrv: the vector in four registers (from v up) by the matrix in v1-v4, which it leaves there, to the same registers
inline void transformVector(MacroAssembler& m, unsigned v)
{
	const VRegister r(v, 128);
	// each element is a register's lane 0: no vector to put together first
	m.Fmul(r.V4S(), v1.V4S(), VRegister(v, 32).S(), 0);
	m.Fmla(r.V4S(), v2.V4S(), VRegister(v + 1, 32).S(), 0);
	m.Fmla(r.V4S(), v3.V4S(), VRegister(v + 2, 32).S(), 0);
	m.Fmla(r.V4S(), v4.V4S(), VRegister(v + 3, 32).S(), 0);
	for (unsigned i = 1; i < 4; i++)
		m.Mov(VRegister(v + i, 32), r.V4S(), i);
}

// Where the status registers are in the context, for the stubs below
struct StatusOffsets { int sr, oldSr, fpscr, oldFpscr, interruptPend; };

// a write to SR, unless it changes the register bank (to slow, nothing changed): old_sr, and the interrupts SR.IMASK and
// BL let through (UpdateSR, SRdecode). x1: the interrupts' state: 16 masks by level, pending, enabled, SR's mask
inline void syncSr(MacroAssembler& m, const StatusOffsets& o, Label *slow)
{
	m.Ldr(w0, MemOperand(x28, o.sr));
	m.Ldr(w3, MemOperand(x28, o.oldSr));
	m.And(w2, w0, Operand(w0, LSR, 1));			// bit 29: RB, in privileged mode (MD)
	m.Eor(w3, w3, w2);
	m.Tbnz(w3, 29, slow);
	m.Lsr(w2, w2, 29);
	m.Mov(w3, w0);
	m.Ubfx(w16, w0, 4, 4);
	m.Bfi(w3, w2, 29, 1);
	m.Ldr(w2, MemOperand(x1, x16, LSL, 2));
	m.Str(w3, MemOperand(x28, o.oldSr));
	m.Ldp(w3, w16, MemOperand(x1, 64));
	m.Tst(w0, 1 << 28);							// BL
	m.Mvn(w2, w2);
	m.Csel(w2, w2, wzr, eq);
	m.And(w3, w3, w16);
	m.Str(w2, MemOperand(x1, 72));
	m.And(w3, w3, w2);
	m.Str(w3, MemOperand(x28, o.interruptPend));
}

// a write to FPSCR, unless it changes the rounding or the denormals (to slow, nothing changed): the cause bits cleared,
// old_fpscr, and to swap when the banks change (w0-w3 free there)
inline void syncFpscr(MacroAssembler& m, const StatusOffsets& o, Label *slow, Label *swap)
{
	m.Ldr(w0, MemOperand(x28, o.fpscr));
	m.Ldr(w1, MemOperand(x28, o.oldFpscr));
	m.Mov(w2, 0x40003);							// DN, RM
	m.And(w0, w0, ~0x3f000u);
	m.Eor(w1, w1, w0);
	m.Tst(w1, w2);
	m.B(slow, ne);
	m.Str(w0, MemOperand(x28, o.fpscr));
	m.Str(w0, MemOperand(x28, o.oldFpscr));
	m.Tbnz(w1, 21, swap);						// FR
}

// 32 bytes to the TA's data: the store queue w0's bit 5 names (the context's start), and a step of the TA's state
// machine. x2: its table, the state after it, before it the limit of the data and where it is written (TaFeed, ta_ctx.h).
// Past the limit, to slow, nothing changed; a transition to handle, to handle, with it in w3. Else on.
inline void feedTa(MacroAssembler& m, int limitOffset, int stateOffset, Label *slow, Label *handle)
{
	m.Ldp(x16, x3, MemOperand(x2, limitOffset));
	m.And(w1, w0, 32);
	m.Add(x1, x28, x1);
	m.Cmp(x3, x16);
	m.B(slow, hs);
	m.Ldr(w16, MemOperand(x1));
	m.Ldrb(w17, MemOperand(x2, stateOffset));
	m.Ldp(q0, q1, MemOperand(x1));
	// the state, the parameter's type (bits 29-31) and its object control's bits 2-6
	m.Lsr(w1, w16, 29);
	m.Ubfx(w16, w16, 2, 5);
	m.Bfi(w1, w17, 3, 8);
	m.Bfi(w16, w1, 5, 11);
	m.Stp(q0, q1, MemOperand(x3, 32, PostIndex));
	m.Ldrb(w1, MemOperand(x2, x16));
	m.Str(x3, MemOperand(x2, limitOffset + 8));
	m.Mov(w3, w1);
	m.Strb(w1, MemOperand(x2, stateOffset));
	m.Tst(w1, 0xF0);
	m.B(handle, ne);
}

// frchg: the 16 registers from v up exchanged with those at x28 + offset
inline void swapBank(MacroAssembler& m, unsigned v, int offset)
{
	m.Ldp(q0, q1, MemOperand(x28, offset));
	m.Ldp(q2, q3, MemOperand(x28, offset + 32));
	for (unsigned i = 0; i < 16; i += 2)
		m.Stp(VRegister(v + i, 32), VRegister(v + i + 1, 32), MemOperand(x28, offset + i * 4));
	for (unsigned i = 0; i < 16; i++)
		m.Mov(VRegister(v + i, 32), VRegister(i / 4, 128).V4S(), i % 4);
}
}
