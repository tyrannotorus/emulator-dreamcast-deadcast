// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright 2026 tyrannotorus, from Deadcast (built on Flycast): https://github.com/tyrannotorus/emulator-dreamcast-deadcast
//
// Deadcast: deadcast_index_bounds (index_bounds.h), in A53 assembly.
//
// The minimum over the indices as they are (the restart index, 0xFFFFFFFF, is the largest u32: it never lowers the
// minimum), the maximum over the indices plus 1 (the restart index wraps to 0: it never raises it). A minimum or a
// maximum does not mind an index seen twice, so what the 8-index loop leaves (0 to 7) is read as the last 8, over
// indices the loop read too; 4 to 7 indices are the first 4 and the last 4. Fewer than 4 (a lone triangle of the
// sorted list): the scalar loop. Two accumulator pairs, and each umax two instructions after the add it reads, for the
// A53's in-order issue (6 cycles of latency on a Q-form operation in llvm-mca's model): 47 indices, 119 cycles there
// (224 with the 0 to 7 left over in the scalar loop, 129 with each umax right after its add).
#include "index_bounds.h"

__asm__(R"(
	.text
	.p2align 4
	.global deadcast_index_bounds
	.type deadcast_index_bounds, %function
deadcast_index_bounds:
	add	x8, x0, w1, uxtw #2
	movi	v7.4s, #1
	cmp	w1, #8
	b.lo	5f
	ldp	q0, q1, [x8, #-32]
	lsr	w3, w1, #3
	add	v2.4s, v0.4s, v7.4s
	add	v3.4s, v1.4s, v7.4s
1:	ldp	q4, q5, [x0], #32
	subs	w3, w3, #1
	add	v16.4s, v4.4s, v7.4s
	add	v17.4s, v5.4s, v7.4s
	umin	v0.4s, v0.4s, v4.4s
	umin	v1.4s, v1.4s, v5.4s
	umax	v2.4s, v2.4s, v16.4s
	umax	v3.4s, v3.4s, v17.4s
	b.ne	1b
2:	umin	v0.4s, v0.4s, v1.4s
	umax	v2.4s, v2.4s, v3.4s
	uminv	s0, v0.4s
	umaxv	s2, v2.4s
	str	s0, [x2]
	fmov	w0, s2
	ret
5:	cmp	w1, #4
	b.lo	6f
	ldr	q0, [x0]
	ldr	q1, [x8, #-16]
	add	v2.4s, v0.4s, v7.4s
	add	v3.4s, v1.4s, v7.4s
	b	2b
6:	mov	w4, #-1
	mov	w5, #0
	cbz	w1, 8f
7:	ldr	w6, [x0], #4
	cmp	w6, w4
	csel	w4, w6, w4, lo
	add	w6, w6, #1
	cmp	w6, w5
	csel	w5, w6, w5, hi
	subs	w1, w1, #1
	b.ne	7b
8:	str	w4, [x2]
	mov	w0, w5
	ret
	.size deadcast_index_bounds, . - deadcast_index_bounds
)");
