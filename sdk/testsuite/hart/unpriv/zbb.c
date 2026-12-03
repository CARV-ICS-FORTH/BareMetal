/*
 * SPDX-FileType: SOURCE
 *
 * SPDX-FileCopyrightText: 2026 ICS/FORTH
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Zbb (basic bit-manipulation). Each instruction gets an EXT_INSN unit that checks it
 * against a base-ISA reference, and the kernels below time real uses of the
 * instructions against base-ISA twins. zbb() probes, fuzzes or benchmarks, depending on
 * `flags`.
 */

#include "ext_probe.h"
#include "ext_bench.h"
#include <test_framework.h>		/* For PROBE_* + REGISTER_HART_UNPRIV */
#include <platform/riscv/hart.h>	/* For hart_state + HS_FLAG_PROBING */
#include <platform/interfaces/uart.h>	/* For uart_getc() (non-blocking fuzz poll) */
#include <platform/utils/utils.h>	/* For INF() */
#include <stddef.h>
#include <stdint.h>

#define ARRAY_SIZE(a)	(sizeof(a) / sizeof((a)[0]))

#define ZBB	".option arch, +zbb\n"

/* Base-ISA references. clz/ctz return 64 for a zero input and the w forms return 32;
 * the w forms look only at the low 32 bits. */
static uint64_t
clz_ref(uint64_t a)
{
	unsigned n = 0;

	if (!a)
		return 64;
	while (!(a >> 63)) {
		a <<= 1;
		n++;
	}
	return n;
}

static uint64_t
clzw_ref(uint64_t a)
{
	uint32_t v = (uint32_t)a;
	unsigned n = 0;

	if (!v)
		return 32;
	while (!(v >> 31)) {
		v <<= 1;
		n++;
	}
	return n;
}

static uint64_t
ctz_ref(uint64_t a)
{
	unsigned n = 0;

	if (!a)
		return 64;
	while (!(a & 1)) {
		a >>= 1;
		n++;
	}
	return n;
}

static uint64_t
ctzw_ref(uint64_t a)
{
	uint32_t v = (uint32_t)a;
	unsigned n = 0;

	if (!v)
		return 32;
	while (!(v & 1)) {
		v >>= 1;
		n++;
	}
	return n;
}

static uint64_t
cpop_ref(uint64_t a)
{
	unsigned n = 0;

	for (; a; a >>= 1)
		n += a & 1;
	return n;
}

static uint64_t
cpopw_ref(uint64_t a)
{
	uint32_t v = (uint32_t)a;
	unsigned n = 0;

	for (; v; v >>= 1)
		n += v & 1;
	return n;
}

/* rol/ror take the amount from rs2[5:0]. The w forms take it from rs2[4:0], rotate the
 * low 32 bits and sign-extend the result. A C shift by the full width is undefined,
 * hence the n == 0 cases. */
static uint64_t
rol_ref(uint64_t a, uint64_t n)
{
	n &= 63;
	return n ? (a << n) | (a >> (64 - n)) : a;
}

static uint64_t
ror_ref(uint64_t a, uint64_t n)
{
	n &= 63;
	return n ? (a >> n) | (a << (64 - n)) : a;
}

static uint64_t
rolw_ref(uint64_t a, uint64_t n)
{
	uint32_t v = (uint32_t)a;

	n &= 31;
	if (n)
		v = (v << n) | (v >> (32 - n));
	return (uint64_t)(int64_t)(int32_t)v;
}

static uint64_t
rorw_ref(uint64_t a, uint64_t n)
{
	uint32_t v = (uint32_t)a;

	n &= 31;
	if (n)
		v = (v >> n) | (v << (32 - n));
	return (uint64_t)(int64_t)(int32_t)v;
}

/* Each byte becomes all ones if any bit in it is set, else all zeros. */
static uint64_t
orcb_ref(uint64_t a)
{
	uint64_t o = 0;

	for (unsigned i = 0; i < 64; i += 8)
		o |= (uint64_t)(((a >> i) & 0xFF) ? 0xFF : 0x00) << i;
	return o;
}

static uint64_t
rev8_ref(uint64_t a)
{
	uint64_t o = 0;

	for (unsigned i = 0; i < 8; i++)
		o |= ((a >> (8 * i)) & 0xFF) << (8 * (7 - i));
	return o;
}

/* The immediate forms write their amount twice on the same line, so the asm and the
 * reference stay in step. 28 and 13 are SHA-512 and SHA-256 Sigma0 amounts. */
EXT_INSN(zbb_andn,   ZBB, "andn   %[r], %[a], %[b]\n", a & ~b)
EXT_INSN(zbb_orn,    ZBB, "orn    %[r], %[a], %[b]\n", a | ~b)
EXT_INSN(zbb_xnor,   ZBB, "xnor   %[r], %[a], %[b]\n", ~(a ^ b))
EXT_INSN(zbb_clz,    ZBB, "clz    %[r], %[a]\n",       clz_ref(a))
EXT_INSN(zbb_clzw,   ZBB, "clzw   %[r], %[a]\n",       clzw_ref(a))
EXT_INSN(zbb_ctz,    ZBB, "ctz    %[r], %[a]\n",       ctz_ref(a))
EXT_INSN(zbb_ctzw,   ZBB, "ctzw   %[r], %[a]\n",       ctzw_ref(a))
EXT_INSN(zbb_cpop,   ZBB, "cpop   %[r], %[a]\n",       cpop_ref(a))
EXT_INSN(zbb_cpopw,  ZBB, "cpopw  %[r], %[a]\n",       cpopw_ref(a))
EXT_INSN(zbb_max,    ZBB, "max    %[r], %[a], %[b]\n", (int64_t)a > (int64_t)b ? a : b)
EXT_INSN(zbb_maxu,   ZBB, "maxu   %[r], %[a], %[b]\n", a > b ? a : b)
EXT_INSN(zbb_min,    ZBB, "min    %[r], %[a], %[b]\n", (int64_t)a < (int64_t)b ? a : b)
EXT_INSN(zbb_minu,   ZBB, "minu   %[r], %[a], %[b]\n", a < b ? a : b)
EXT_INSN(zbb_sext_b, ZBB, "sext.b %[r], %[a]\n",       (uint64_t)(int64_t)(int8_t)a)
EXT_INSN(zbb_sext_h, ZBB, "sext.h %[r], %[a]\n",       (uint64_t)(int64_t)(int16_t)a)
EXT_INSN(zbb_zext_h, ZBB, "zext.h %[r], %[a]\n",       (uint64_t)(uint16_t)a)
EXT_INSN(zbb_rol,    ZBB, "rol    %[r], %[a], %[b]\n", rol_ref(a, b))
EXT_INSN(zbb_rolw,   ZBB, "rolw   %[r], %[a], %[b]\n", rolw_ref(a, b))
EXT_INSN(zbb_ror,    ZBB, "ror    %[r], %[a], %[b]\n", ror_ref(a, b))
EXT_INSN(zbb_rorw,   ZBB, "rorw   %[r], %[a], %[b]\n", rorw_ref(a, b))
EXT_INSN(zbb_rori,   ZBB, "rori   %[r], %[a], 28\n",   ror_ref(a, 28))
EXT_INSN(zbb_roriw,  ZBB, "roriw  %[r], %[a], 13\n",   rorw_ref(a, 13))
EXT_INSN(zbb_orc_b,  ZBB, "orc.b  %[r], %[a]\n",       orcb_ref(a))
EXT_INSN(zbb_rev8,   ZBB, "rev8   %[r], %[a]\n",       rev8_ref(a))

static const struct ext_unit zbb_units[] = {
	{ "andn",   zbb_andn   },
	{ "orn",    zbb_orn    },
	{ "xnor",   zbb_xnor   },
	{ "clz",    zbb_clz    },
	{ "clzw",   zbb_clzw   },
	{ "ctz",    zbb_ctz    },
	{ "ctzw",   zbb_ctzw   },
	{ "cpop",   zbb_cpop   },
	{ "cpopw",  zbb_cpopw  },
	{ "max",    zbb_max    },
	{ "maxu",   zbb_maxu   },
	{ "min",    zbb_min    },
	{ "minu",   zbb_minu   },
	{ "sext.b", zbb_sext_b },
	{ "sext.h", zbb_sext_h },
	{ "zext.h", zbb_zext_h },
	{ "rol",    zbb_rol    },
	{ "rolw",   zbb_rolw   },
	{ "ror",    zbb_ror    },
	{ "rorw",   zbb_rorw   },
	{ "rori",   zbb_rori   },
	{ "roriw",  zbb_roriw  },
	{ "orc.b",  zbb_orc_b  },
	{ "rev8",   zbb_rev8   },
};

/*
 * Benchmark kernels. Each feeds its result back into acc, so every iteration depends on
 * the one before; norvc keeps every instruction 4 bytes. Constants are set up before
 * the loop, where the N-vs-2N differential cancels their cost. Counts are per
 * iteration.
 */

/* Hamming distance: cpop of acc ^ k counts the bits that differ, and cpopw of the xnor
 * counts the bits that match in the low word. 8 instructions. */
static uint64_t
kern_popcnt_ext(uint64_t acc, uint64_t k, uint64_t n)
{
	asm volatile(".option push\n.option norvc\n" ZBB
		     "1:\n"
		     "xor   t0, %[acc], %[k]\n"		/* bits differing from the key */
		     "cpop  t1, t0\n"			/* Hamming distance, 64 bits   */
		     "xnor  t0, %[acc], %[k]\n"		/* bits matching the key       */
		     "cpopw t2, t0\n"			/* ...counted in the low word  */
		     "add   %[acc], %[acc], t1\n"
		     "add   %[acc], %[acc], t2\n"
		     "addi  %[n], %[n], -1\n"
		     "bnez  %[n], 1b\n"
		     ".option pop\n"
		     : [acc] "+r"(acc), [n] "+r"(n)
		     : [k] "r"(k)
		     : "t0", "t1", "t2", "memory");
	return acc;
}

/* The twin runs a SWAR popcount twice. 33 instructions. */
static uint64_t
kern_popcnt_base(uint64_t acc, uint64_t k, uint64_t n)
{
	/* SWAR popcount: count the bits in 2-bit fields, then 4-bit, then bytes, and sum
	 * the bytes with one multiply. Each mask keeps every other field, so a shifted
	 * neighbour can't spill into the next count. */
	uint64_t c55 = 0x5555555555555555ULL;	/* low bit of each pair       */
	uint64_t c33 = 0x3333333333333333ULL;	/* low half of each nibble    */
	uint64_t c0f = 0x0F0F0F0F0F0F0F0FULL;	/* low half of each byte      */
	uint64_t c01 = 0x0101010101010101ULL;	/* one per byte, for the sum  */

	asm volatile(".option push\n.option norvc\n"
		     "1:\n"
		     "xor   t0, %[acc], %[k]\n"
		     "srli  t1, t0, 1\n"		/* popcount of t0 -> t1:       */
		     "and   t1, t1, %[c55]\n"
		     "sub   t1, t0, t1\n"		/* counts in 2-bit fields      */
		     "srli  t2, t1, 2\n"
		     "and   t2, t2, %[c33]\n"
		     "and   t1, t1, %[c33]\n"
		     "add   t1, t1, t2\n"		/* counts in 4-bit fields      */
		     "srli  t2, t1, 4\n"
		     "add   t1, t1, t2\n"
		     "and   t1, t1, %[c0f]\n"		/* counts in bytes             */
		     "mul   t1, t1, %[c01]\n"		/* byte sum lands in bits 63:56 */
		     "srli  t1, t1, 56\n"
		     "xor   t0, %[acc], %[k]\n"
		     "not   t0, t0\n"
		     "slli  t2, t0, 32\n"
		     "srli  t2, t2, 32\n"		/* zero-extend the low word    */
		     "srli  t3, t2, 1\n"		/* ...and popcount that        */
		     "and   t3, t3, %[c55]\n"
		     "sub   t2, t2, t3\n"
		     "srli  t3, t2, 2\n"
		     "and   t3, t3, %[c33]\n"
		     "and   t2, t2, %[c33]\n"
		     "add   t2, t2, t3\n"
		     "srli  t3, t2, 4\n"
		     "add   t2, t2, t3\n"
		     "and   t2, t2, %[c0f]\n"
		     "mul   t2, t2, %[c01]\n"
		     "srli  t2, t2, 56\n"
		     "add   %[acc], %[acc], t1\n"
		     "add   %[acc], %[acc], t2\n"
		     "addi  %[n], %[n], -1\n"
		     "bnez  %[n], 1b\n"
		     ".option pop\n"
		     : [acc] "+r"(acc), [n] "+r"(n)
		     : [k] "r"(k), [c55] "r"(c55), [c33] "r"(c33),
		       [c0f] "r"(c0f), [c01] "r"(c01)
		     : "t0", "t1", "t2", "t3", "memory");
	return acc;
}

/* SHA-512 Sigma0 = ror(x,28) ^ ror(x,34) ^ ror(x,39), and SHA-256 Sigma0 =
 * ror(x,2) ^ ror(x,13) ^ ror(x,22) on the low word. 13 instructions. */
static uint64_t
kern_sha_ext(uint64_t acc, uint64_t k, uint64_t n)
{
	(void)k;

	asm volatile(".option push\n.option norvc\n" ZBB
		     "1:\n"
		     "rori  t0, %[acc], 28\n"		/* SHA-512 Sigma0              */
		     "rori  t1, %[acc], 34\n"
		     "rori  t2, %[acc], 39\n"
		     "xor   t0, t0, t1\n"
		     "xor   t0, t0, t2\n"
		     "roriw t1, %[acc], 2\n"		/* SHA-256 Sigma0, low word    */
		     "roriw t2, %[acc], 13\n"
		     "roriw t3, %[acc], 22\n"
		     "xor   t1, t1, t2\n"
		     "xor   t1, t1, t3\n"
		     "xor   %[acc], t0, t1\n"		/* fold both into the chain    */
		     "addi  %[n], %[n], -1\n"
		     "bnez  %[n], 1b\n"
		     ".option pop\n"
		     : [acc] "+r"(acc), [n] "+r"(n)
		     :
		     : "t0", "t1", "t2", "t3", "memory");
	return acc;
}

/* Each rotate is srli + slli + or. The word-width ones use srliw/slliw, which handle
 * the 32-bit width and the sign extension themselves. 25 instructions. */
static uint64_t
kern_sha_base(uint64_t acc, uint64_t k, uint64_t n)
{
	(void)k;

	asm volatile(".option push\n.option norvc\n"
		     "1:\n"
		     "srli  t0, %[acc], 28\n"		/* ror 28 = srli | slli        */
		     "slli  t1, %[acc], 36\n"
		     "or    t0, t0, t1\n"
		     "srli  t1, %[acc], 34\n"		/* ror 34                      */
		     "slli  t2, %[acc], 30\n"
		     "or    t1, t1, t2\n"
		     "srli  t2, %[acc], 39\n"		/* ror 39                      */
		     "slli  t3, %[acc], 25\n"
		     "or    t2, t2, t3\n"
		     "xor   t0, t0, t1\n"
		     "xor   t0, t0, t2\n"		/* Sigma0, 64-bit              */
		     "srliw t2, %[acc], 2\n"		/* rorw 2: the w forms carry   */
		     "slliw t3, %[acc], 30\n"		/* the width and the sign      */
		     "or    t2, t2, t3\n"
		     "srliw t3, %[acc], 13\n"		/* rorw 13                     */
		     "slliw t4, %[acc], 19\n"
		     "or    t3, t3, t4\n"
		     "srliw t4, %[acc], 22\n"		/* rorw 22                     */
		     "slliw t5, %[acc], 10\n"
		     "or    t4, t4, t5\n"
		     "xor   t2, t2, t3\n"
		     "xor   t2, t2, t4\n"		/* Sigma0, low word            */
		     "xor   %[acc], t0, t2\n"
		     "addi  %[n], %[n], -1\n"
		     "bnez  %[n], 1b\n"
		     ".option pop\n"
		     : [acc] "+r"(acc), [n] "+r"(n)
		     :
		     : "t0", "t1", "t2", "t3", "t4", "t5", "memory");
	return acc;
}

/* RC5 half-round B = rol(B ^ A, A) + S, with acc as A and k as both B and the round
 * key, so the rotate amount is data. The three rotates after it repeat that shape in the
 * other direction and at word width, each by a value computed in the same iteration.
 * 11 instructions. */
static uint64_t
kern_rc5_ext(uint64_t acc, uint64_t k, uint64_t n)
{
	asm volatile(".option push\n.option norvc\n" ZBB
		     "1:\n"
		     "xor   t0, %[acc], %[k]\n"		/* B ^ A                       */
		     "rol   t1, t0, %[acc]\n"		/* <<< A: the amount is data   */
		     "add   t1, t1, %[k]\n"		/* + S, giving the new B       */
		     "rolw  t3, t0, t1\n"		/* same shape, by the new B    */
		     "ror   t2, t1, t3\n"		/* inverse direction, by data  */
		     "rorw  t4, t2, t3\n"
		     "xor   t1, t1, t2\n"
		     "xor   t3, t3, t4\n"
		     "xor   %[acc], t1, t3\n"
		     "addi  %[n], %[n], -1\n"
		     "bnez  %[n], 1b\n"
		     ".option pop\n"
		     : [acc] "+r"(acc), [n] "+r"(n)
		     : [k] "r"(k)
		     : "t0", "t1", "t2", "t3", "t4", "memory");
	return acc;
}

/* Each rotate is neg + sll + srl + or, which also works for a zero amount: -0 is 0, so
 * both shifts are by zero. The w forms use sllw/srlw, which sign-extend their 32-bit
 * result. The last two rotates share an amount, so -t3 is computed once.
 * 22 instructions. */
static uint64_t
kern_rc5_base(uint64_t acc, uint64_t k, uint64_t n)
{
	asm volatile(".option push\n.option norvc\n"
		     "1:\n"
		     "xor   t0, %[acc], %[k]\n"
		     "neg   t5, %[acc]\n"		/* rol(t0, acc) -> t1          */
		     "sll   t1, t0, %[acc]\n"
		     "srl   t6, t0, t5\n"		/* shift by -acc, i.e. 64 - acc */
		     "or    t1, t1, t6\n"
		     "add   t1, t1, %[k]\n"		/* + round key                 */
		     "neg   t5, t1\n"			/* rolw(t0, t1) -> t3          */
		     "sllw  t3, t0, t1\n"
		     "srlw  t6, t0, t5\n"
		     "or    t3, t3, t6\n"
		     "neg   t5, t3\n"			/* ror(t1, t3) -> t2           */
		     "srl   t2, t1, t3\n"
		     "sll   t6, t1, t5\n"
		     "or    t2, t2, t6\n"
		     "srlw  t4, t2, t3\n"		/* rorw(t2, t3) -> t4; t5 still */
		     "sllw  t6, t2, t5\n"		/* holds -t3 from the line above */
		     "or    t4, t4, t6\n"
		     "xor   t1, t1, t2\n"
		     "xor   t3, t3, t4\n"
		     "xor   %[acc], t1, t3\n"
		     "addi  %[n], %[n], -1\n"
		     "bnez  %[n], 1b\n"
		     ".option pop\n"
		     : [acc] "+r"(acc), [n] "+r"(n)
		     : [k] "r"(k)
		     : "t0", "t1", "t2", "t3", "t4", "t5", "t6", "memory");
	return acc;
}

/* Byte scan, the inner step of strlen: orc.b sets every non-zero byte to all ones, so
 * after a not, ctz >> 3 is the index of the first zero byte. rev8 byte-swaps the word.
 * 7 instructions. */
static uint64_t
kern_bscan_ext(uint64_t acc, uint64_t k, uint64_t n)
{
	(void)k;

	asm volatile(".option push\n.option norvc\n" ZBB
		     "1:\n"
		     "orc.b t0, %[acc]\n"		/* all ones per non-zero byte  */
		     "not   t0, t0\n"			/* ...so ones mark zero bytes  */
		     "ctz   t1, t0\n"			/* >> 3 is the first zero byte */
		     "rev8  t2, %[acc]\n"		/* byte-swap the whole word    */
		     "add   %[acc], t2, t1\n"
		     "addi  %[n], %[n], -1\n"
		     "bnez  %[n], 1b\n"
		     ".option pop\n"
		     : [acc] "+r"(acc), [n] "+r"(n)
		     :
		     : "t0", "t1", "t2", "memory");
	return acc;
}

/* The twin does all three in software: a SWAR zero-byte test, a popcount for ctz, and a
 * three-stage byte swap. 39 instructions. */
static uint64_t
kern_bscan_base(uint64_t acc, uint64_t k, uint64_t n)
{
	/* orc.b: adding 0x7F to a byte's low seven bits carries into bit 7 if any of them
	 * is set. ctz: the popcount of kern_popcnt_base, on the bits below the lowest set
	 * bit. rev8: swap bytes, then halfwords, then words. */
	uint64_t c7f = 0x7F7F7F7F7F7F7F7FULL;	/* low 7 bits of each byte    */
	uint64_t c80 = 0x8080808080808080ULL;	/* bit 7 of each byte         */
	uint64_t c55 = 0x5555555555555555ULL;	/* low bit of each pair       */
	uint64_t c33 = 0x3333333333333333ULL;	/* low half of each nibble    */
	uint64_t c0f = 0x0F0F0F0F0F0F0F0FULL;	/* low half of each byte      */
	uint64_t c01 = 0x0101010101010101ULL;	/* one per byte, for the sum  */
	uint64_t cff = 0x00FF00FF00FF00FFULL;	/* every other byte           */
	uint64_t cffff = 0x0000FFFF0000FFFFULL;	/* every other halfword       */

	(void)k;

	asm volatile(".option push\n.option norvc\n"
		     "1:\n"
		     "and   t0, %[acc], %[c7f]\n"	/* orc.b: carry any set bit in */
		     "add   t0, t0, %[c7f]\n"		/* bits 6:0 up into bit 7      */
		     "or    t0, t0, %[acc]\n"		/* fold the original bit 7 in  */
		     "and   t0, t0, %[c80]\n"		/* one flag bit per byte       */
		     "srli  t1, t0, 7\n"
		     "sub   t1, t0, t1\n"		/* 0x80 -> 0x7F per set lane   */
		     "or    t0, t0, t1\n"		/* 0x80 | 0x7F = 0xFF          */
		     "not   t0, t0\n"
		     "neg   t1, t0\n"			/* ctz: isolate the lowest set */
		     "and   t1, t1, t0\n"		/* bit, x & -x                 */
		     "addi  t1, t1, -1\n"		/* fill the bits below it...   */
		     "srli  t2, t1, 1\n"		/* ...and count them           */
		     "and   t2, t2, %[c55]\n"
		     "sub   t1, t1, t2\n"
		     "srli  t2, t1, 2\n"
		     "and   t2, t2, %[c33]\n"
		     "and   t1, t1, %[c33]\n"
		     "add   t1, t1, t2\n"
		     "srli  t2, t1, 4\n"
		     "add   t1, t1, t2\n"
		     "and   t1, t1, %[c0f]\n"
		     "mul   t1, t1, %[c01]\n"
		     "srli  t1, t1, 56\n"
		     "srli  t3, %[acc], 8\n"		/* rev8, the usual three-stage */
		     "and   t3, t3, %[cff]\n"		/* swap: bytes within each     */
		     "and   t2, %[acc], %[cff]\n"	/* 16-bit group...             */
		     "slli  t2, t2, 8\n"
		     "or    t2, t2, t3\n"
		     "srli  t3, t2, 16\n"		/* ...then halves within each  */
		     "and   t3, t3, %[cffff]\n"		/* 32-bit group...             */
		     "and   t2, t2, %[cffff]\n"
		     "slli  t2, t2, 16\n"
		     "or    t2, t2, t3\n"
		     "srli  t3, t2, 32\n"		/* ...then the two halves      */
		     "slli  t2, t2, 32\n"
		     "or    t2, t2, t3\n"
		     "add   %[acc], t2, t1\n"
		     "addi  %[n], %[n], -1\n"
		     "bnez  %[n], 1b\n"
		     ".option pop\n"
		     : [acc] "+r"(acc), [n] "+r"(n)
		     : [c7f] "r"(c7f), [c80] "r"(c80), [c55] "r"(c55),
		       [c33] "r"(c33), [c0f] "r"(c0f), [c01] "r"(c01),
		       [cff] "r"(cff), [cffff] "r"(cffff)
		     : "t0", "t1", "t2", "t3", "memory");
	return acc;
}

/* Normalise, as in soft-float: shift acc right by its top six bits, then shift the
 * result left by its clz so the top set bit lands on bit 63. clzw and ctzw count on the
 * low words, and orn folds in the inverted input. The multiply by k (odd) scrambles acc
 * for the next iteration. 14 instructions. */
static uint64_t
kern_norm_ext(uint64_t acc, uint64_t k, uint64_t n)
{
	asm volatile(".option push\n.option norvc\n" ZBB
		     "1:\n"
		     "srli  t0, %[acc], 58\n"		/* shift amount: top six bits  */
		     "srl   t0, %[acc], t0\n"		/* x: acc scaled down          */
		     "clz   t1, t0\n"			/* leading zeros of x          */
		     "sll   t2, t0, t1\n"		/* normalise: top bit to 63    */
		     "clzw  t3, t0\n"			/* leading zeros, low word     */
		     "ctzw  t4, t2\n"			/* trailing zeros, low word    */
		     "orn   t2, t2, t0\n"		/* normalised | ~x             */
		     "add   t2, t2, t1\n"		/* fold the three counts in    */
		     "add   t2, t2, t3\n"
		     "add   t2, t2, t4\n"
		     "add   %[acc], %[acc], t2\n"
		     "mul   %[acc], %[acc], %[k]\n"	/* scramble for the next round */
		     "addi  %[n], %[n], -1\n"
		     "bnez  %[n], 1b\n"
		     ".option pop\n"
		     : [acc] "+r"(acc), [n] "+r"(n)
		     : [k] "r"(k)
		     : "t0", "t1", "t2", "t3", "t4", "memory");
	return acc;
}

/* clz: smear the top set bit down over every bit below it, popcount, and subtract from
 * the width. ctzw: popcount the bits below the lowest set bit. 81 instructions. */
static uint64_t
kern_norm_base(uint64_t acc, uint64_t k, uint64_t n)
{
	uint64_t c55 = 0x5555555555555555ULL;	/* low bit of each pair       */
	uint64_t c33 = 0x3333333333333333ULL;	/* low half of each nibble    */
	uint64_t c0f = 0x0F0F0F0F0F0F0F0FULL;	/* low half of each byte      */
	uint64_t c01 = 0x0101010101010101ULL;	/* one per byte, for the sum  */

	asm volatile(".option push\n.option norvc\n"
		     "1:\n"
		     "srli  t0, %[acc], 58\n"
		     "srl   t0, %[acc], t0\n"
		     "srli  t6, t0, 1\n"		/* clz: smear the top set bit  */
		     "or    t5, t0, t6\n"		/* down, by 1, 2, 4, ... 32    */
		     "srli  t6, t5, 2\n"
		     "or    t5, t5, t6\n"
		     "srli  t6, t5, 4\n"
		     "or    t5, t5, t6\n"
		     "srli  t6, t5, 8\n"
		     "or    t5, t5, t6\n"
		     "srli  t6, t5, 16\n"
		     "or    t5, t5, t6\n"
		     "srli  t6, t5, 32\n"
		     "or    t5, t5, t6\n"
		     "srli  t6, t5, 1\n"		/* popcount of the smear       */
		     "and   t6, t6, %[c55]\n"
		     "sub   t5, t5, t6\n"
		     "srli  t6, t5, 2\n"
		     "and   t6, t6, %[c33]\n"
		     "and   t5, t5, %[c33]\n"
		     "add   t5, t5, t6\n"
		     "srli  t6, t5, 4\n"
		     "add   t5, t5, t6\n"
		     "and   t5, t5, %[c0f]\n"
		     "mul   t5, t5, %[c01]\n"
		     "srli  t5, t5, 56\n"
		     "neg   t1, t5\n"			/* clz = 64 - popcount         */
		     "addi  t1, t1, 64\n"
		     "sll   t2, t0, t1\n"		/* normalise                   */
		     "slli  t5, t0, 32\n"		/* clzw: zero-extend the low   */
		     "srli  t5, t5, 32\n"		/* word, then the same again   */
		     "srli  t6, t5, 1\n"
		     "or    t5, t5, t6\n"
		     "srli  t6, t5, 2\n"
		     "or    t5, t5, t6\n"
		     "srli  t6, t5, 4\n"
		     "or    t5, t5, t6\n"
		     "srli  t6, t5, 8\n"
		     "or    t5, t5, t6\n"
		     "srli  t6, t5, 16\n"
		     "or    t5, t5, t6\n"
		     "srli  t6, t5, 1\n"
		     "and   t6, t6, %[c55]\n"
		     "sub   t5, t5, t6\n"
		     "srli  t6, t5, 2\n"
		     "and   t6, t6, %[c33]\n"
		     "and   t5, t5, %[c33]\n"
		     "add   t5, t5, t6\n"
		     "srli  t6, t5, 4\n"
		     "add   t5, t5, t6\n"
		     "and   t5, t5, %[c0f]\n"
		     "mul   t5, t5, %[c01]\n"
		     "srli  t5, t5, 56\n"
		     "neg   t3, t5\n"			/* clzw = 32 - popcount        */
		     "addi  t3, t3, 32\n"
		     "neg   t4, t2\n"			/* ctzw: isolate the lowest    */
		     "and   t4, t4, t2\n"		/* set bit, x & -x             */
		     "addi  t4, t4, -1\n"		/* fill the bits below it      */
		     "slli  t4, t4, 32\n"		/* keep the low word only      */
		     "srli  t4, t4, 32\n"
		     "srli  t6, t4, 1\n"		/* ...and count them           */
		     "and   t6, t6, %[c55]\n"
		     "sub   t4, t4, t6\n"
		     "srli  t6, t4, 2\n"
		     "and   t6, t6, %[c33]\n"
		     "and   t4, t4, %[c33]\n"
		     "add   t4, t4, t6\n"
		     "srli  t6, t4, 4\n"
		     "add   t4, t4, t6\n"
		     "and   t4, t4, %[c0f]\n"
		     "mul   t4, t4, %[c01]\n"
		     "srli  t4, t4, 56\n"
		     "not   t5, t0\n"			/* orn = not + or              */
		     "or    t2, t2, t5\n"
		     "add   t2, t2, t1\n"
		     "add   t2, t2, t3\n"
		     "add   t2, t2, t4\n"
		     "add   %[acc], %[acc], t2\n"
		     "mul   %[acc], %[acc], %[k]\n"
		     "addi  %[n], %[n], -1\n"
		     "bnez  %[n], 1b\n"
		     ".option pop\n"
		     : [acc] "+r"(acc), [n] "+r"(n)
		     : [k] "r"(k), [c55] "r"(c55), [c33] "r"(c33),
		       [c0f] "r"(c0f), [c01] "r"(c01)
		     : "t0", "t1", "t2", "t3", "t4", "t5", "t6", "memory");
	return acc;
}

/*
 * Keccak (SHA-3) theta and chi on one plane of five 64-bit lanes, s0..s4, kept in
 * registers and seeded from acc and k before the loop. Each iteration adds k to s0 so
 * carries mix bit positions; without that, either step alone soon repeats. The lanes
 * are folded into the return value after the loop.
 */

/* Theta: D[x] = s[x-1] ^ rotl(s[x+1], 1), then s[x] ^= D[x]. On one plane each lane
 * is its own column parity. rotl by 1 is rori by 63. 18 instructions. */
static uint64_t
kern_theta_ext(uint64_t acc, uint64_t k, uint64_t n)
{
	uint64_t s0 = acc;
	uint64_t s1 = s0 * k + 1;
	uint64_t s2 = s1 * k + 1;
	uint64_t s3 = s2 * k + 1;
	uint64_t s4 = s3 * k + 1;

	asm volatile(".option push\n.option norvc\n" ZBB
		     "1:\n"
		     "rori  t0, %[s1], 63\n"		/* D0 = s4 ^ rotl(s1, 1)       */
		     "xor   t0, t0, %[s4]\n"
		     "rori  t1, %[s2], 63\n"		/* D1 = s0 ^ rotl(s2, 1)       */
		     "xor   t1, t1, %[s0]\n"
		     "rori  t2, %[s3], 63\n"		/* D2 = s1 ^ rotl(s3, 1)       */
		     "xor   t2, t2, %[s1]\n"
		     "rori  t3, %[s4], 63\n"		/* D3 = s2 ^ rotl(s4, 1)       */
		     "xor   t3, t3, %[s2]\n"
		     "rori  t4, %[s0], 63\n"		/* D4 = s3 ^ rotl(s0, 1)       */
		     "xor   t4, t4, %[s3]\n"
		     "xor   %[s0], %[s0], t0\n"		/* apply D to each lane        */
		     "xor   %[s1], %[s1], t1\n"
		     "xor   %[s2], %[s2], t2\n"
		     "xor   %[s3], %[s3], t3\n"
		     "xor   %[s4], %[s4], t4\n"
		     "add   %[s0], %[s0], %[k]\n"
		     "addi  %[n], %[n], -1\n"
		     "bnez  %[n], 1b\n"
		     ".option pop\n"
		     : [s0] "+r"(s0), [s1] "+r"(s1), [s2] "+r"(s2), [s3] "+r"(s3),
		       [s4] "+r"(s4), [n] "+r"(n)
		     : [k] "r"(k)
		     : "t0", "t1", "t2", "t3", "t4", "memory");
	return s0 ^ s1 ^ s2 ^ s3 ^ s4;
}

/* rotl by 1 is slli + srli + or. 28 instructions. */
static uint64_t
kern_theta_base(uint64_t acc, uint64_t k, uint64_t n)
{
	uint64_t s0 = acc;
	uint64_t s1 = s0 * k + 1;
	uint64_t s2 = s1 * k + 1;
	uint64_t s3 = s2 * k + 1;
	uint64_t s4 = s3 * k + 1;

	asm volatile(".option push\n.option norvc\n"
		     "1:\n"
		     "slli  t0, %[s1], 1\n"		/* rotl(s1, 1)                 */
		     "srli  t5, %[s1], 63\n"
		     "or    t0, t0, t5\n"
		     "xor   t0, t0, %[s4]\n"		/* D0                          */
		     "slli  t1, %[s2], 1\n"
		     "srli  t5, %[s2], 63\n"
		     "or    t1, t1, t5\n"
		     "xor   t1, t1, %[s0]\n"		/* D1                          */
		     "slli  t2, %[s3], 1\n"
		     "srli  t5, %[s3], 63\n"
		     "or    t2, t2, t5\n"
		     "xor   t2, t2, %[s1]\n"		/* D2                          */
		     "slli  t3, %[s4], 1\n"
		     "srli  t5, %[s4], 63\n"
		     "or    t3, t3, t5\n"
		     "xor   t3, t3, %[s2]\n"		/* D3                          */
		     "slli  t4, %[s0], 1\n"
		     "srli  t5, %[s0], 63\n"
		     "or    t4, t4, t5\n"
		     "xor   t4, t4, %[s3]\n"		/* D4                          */
		     "xor   %[s0], %[s0], t0\n"
		     "xor   %[s1], %[s1], t1\n"
		     "xor   %[s2], %[s2], t2\n"
		     "xor   %[s3], %[s3], t3\n"
		     "xor   %[s4], %[s4], t4\n"
		     "add   %[s0], %[s0], %[k]\n"
		     "addi  %[n], %[n], -1\n"
		     "bnez  %[n], 1b\n"
		     ".option pop\n"
		     : [s0] "+r"(s0), [s1] "+r"(s1), [s2] "+r"(s2), [s3] "+r"(s3),
		       [s4] "+r"(s4), [n] "+r"(n)
		     : [k] "r"(k)
		     : "t0", "t1", "t2", "t3", "t4", "t5", "memory");
	return s0 ^ s1 ^ s2 ^ s3 ^ s4;
}

/* Chi: s[x] ^= ~s[x+1] & s[x+2], using the lanes from before the update. andn rd, rs1,
 * rs2 is rs1 & ~rs2, so s[x+2] goes first. 13 instructions. */
static uint64_t
kern_chi_ext(uint64_t acc, uint64_t k, uint64_t n)
{
	uint64_t s0 = acc;
	uint64_t s1 = s0 * k + 1;
	uint64_t s2 = s1 * k + 1;
	uint64_t s3 = s2 * k + 1;
	uint64_t s4 = s3 * k + 1;

	asm volatile(".option push\n.option norvc\n" ZBB
		     "1:\n"
		     "andn  t0, %[s2], %[s1]\n"		/* ~s1 & s2                    */
		     "andn  t1, %[s3], %[s2]\n"		/* ~s2 & s3                    */
		     "andn  t2, %[s4], %[s3]\n"		/* ~s3 & s4                    */
		     "andn  t3, %[s0], %[s4]\n"		/* ~s4 & s0                    */
		     "andn  t4, %[s1], %[s0]\n"		/* ~s0 & s1                    */
		     "xor   %[s0], %[s0], t0\n"
		     "xor   %[s1], %[s1], t1\n"
		     "xor   %[s2], %[s2], t2\n"
		     "xor   %[s3], %[s3], t3\n"
		     "xor   %[s4], %[s4], t4\n"
		     "add   %[s0], %[s0], %[k]\n"
		     "addi  %[n], %[n], -1\n"
		     "bnez  %[n], 1b\n"
		     ".option pop\n"
		     : [s0] "+r"(s0), [s1] "+r"(s1), [s2] "+r"(s2), [s3] "+r"(s3),
		       [s4] "+r"(s4), [n] "+r"(n)
		     : [k] "r"(k)
		     : "t0", "t1", "t2", "t3", "t4", "memory");
	return s0 ^ s1 ^ s2 ^ s3 ^ s4;
}

/* Each andn is not + and. 18 instructions. */
static uint64_t
kern_chi_base(uint64_t acc, uint64_t k, uint64_t n)
{
	uint64_t s0 = acc;
	uint64_t s1 = s0 * k + 1;
	uint64_t s2 = s1 * k + 1;
	uint64_t s3 = s2 * k + 1;
	uint64_t s4 = s3 * k + 1;

	asm volatile(".option push\n.option norvc\n"
		     "1:\n"
		     "not   t5, %[s1]\n"
		     "and   t0, %[s2], t5\n"
		     "not   t5, %[s2]\n"
		     "and   t1, %[s3], t5\n"
		     "not   t5, %[s3]\n"
		     "and   t2, %[s4], t5\n"
		     "not   t5, %[s4]\n"
		     "and   t3, %[s0], t5\n"
		     "not   t5, %[s0]\n"
		     "and   t4, %[s1], t5\n"
		     "xor   %[s0], %[s0], t0\n"
		     "xor   %[s1], %[s1], t1\n"
		     "xor   %[s2], %[s2], t2\n"
		     "xor   %[s3], %[s3], t3\n"
		     "xor   %[s4], %[s4], t4\n"
		     "add   %[s0], %[s0], %[k]\n"
		     "addi  %[n], %[n], -1\n"
		     "bnez  %[n], 1b\n"
		     ".option pop\n"
		     : [s0] "+r"(s0), [s1] "+r"(s1), [s2] "+r"(s2), [s3] "+r"(s3),
		       [s4] "+r"(s4), [n] "+r"(n)
		     : [k] "r"(k)
		     : "t0", "t1", "t2", "t3", "t4", "t5", "memory");
	return s0 ^ s1 ^ s2 ^ s3 ^ s4;
}

/* Internet checksum (RFC 1071) of acc's four 16-bit words: add them, fold the carries
 * back in twice, and complement. 21 instructions. */
static uint64_t
kern_csum_ext(uint64_t acc, uint64_t k, uint64_t n)
{
	asm volatile(".option push\n.option norvc\n" ZBB
		     "1:\n"
		     "zext.h t0, %[acc]\n"		/* word 0                      */
		     "srli   t1, %[acc], 16\n"
		     "zext.h t1, t1\n"			/* word 1                      */
		     "srli   t2, %[acc], 32\n"
		     "zext.h t2, t2\n"			/* word 2                      */
		     "srli   t3, %[acc], 48\n"		/* word 3                      */
		     "add    t0, t0, t1\n"		/* sum                         */
		     "add    t0, t0, t2\n"
		     "add    t0, t0, t3\n"
		     "srli   t1, t0, 16\n"		/* fold the carries in         */
		     "zext.h t0, t0\n"
		     "add    t0, t0, t1\n"
		     "srli   t1, t0, 16\n"		/* ...and any new carry        */
		     "zext.h t0, t0\n"
		     "add    t0, t0, t1\n"
		     "not    t0, t0\n"			/* checksum = ~sum             */
		     "zext.h t0, t0\n"
		     "add    %[acc], %[acc], t0\n"
		     "mul    %[acc], %[acc], %[k]\n"	/* scramble for the next round */
		     "addi   %[n], %[n], -1\n"
		     "bnez   %[n], 1b\n"
		     ".option pop\n"
		     : [acc] "+r"(acc), [n] "+r"(n)
		     : [k] "r"(k)
		     : "t0", "t1", "t2", "t3", "memory");
	return acc;
}

/* zext.h is slli + srli. A word above bit 0 takes two shifts either way. 25 instructions. */
static uint64_t
kern_csum_base(uint64_t acc, uint64_t k, uint64_t n)
{
	asm volatile(".option push\n.option norvc\n"
		     "1:\n"
		     "slli  t0, %[acc], 48\n"		/* word 0                      */
		     "srli  t0, t0, 48\n"
		     "slli  t1, %[acc], 32\n"		/* word 1                      */
		     "srli  t1, t1, 48\n"
		     "slli  t2, %[acc], 16\n"		/* word 2                      */
		     "srli  t2, t2, 48\n"
		     "srli  t3, %[acc], 48\n"		/* word 3                      */
		     "add   t0, t0, t1\n"
		     "add   t0, t0, t2\n"
		     "add   t0, t0, t3\n"
		     "srli  t1, t0, 16\n"
		     "slli  t0, t0, 48\n"
		     "srli  t0, t0, 48\n"
		     "add   t0, t0, t1\n"
		     "srli  t1, t0, 16\n"
		     "slli  t0, t0, 48\n"
		     "srli  t0, t0, 48\n"
		     "add   t0, t0, t1\n"
		     "not   t0, t0\n"
		     "slli  t0, t0, 48\n"
		     "srli  t0, t0, 48\n"
		     "add   %[acc], %[acc], t0\n"
		     "mul   %[acc], %[acc], %[k]\n"
		     "addi  %[n], %[n], -1\n"
		     "bnez  %[n], 1b\n"
		     ".option pop\n"
		     : [acc] "+r"(acc), [n] "+r"(n)
		     : [k] "r"(k)
		     : "t0", "t1", "t2", "t3", "memory");
	return acc;
}

/* int8 dot product of four byte pairs, x from acc and y from the high half of acc * k, then requantized.
 * 29 instructions. */
static uint64_t
kern_dot8_ext(uint64_t acc, uint64_t k, uint64_t n)
{
	uint64_t smin = (uint64_t)(int64_t)-128;
	uint64_t smax = 127ULL;

	asm volatile(".option push\n.option norvc\n" ZBB
		     "1:\n"
		     "mulhu  t3, %[acc], %[k]\n"	/* y vector                    */
		     "sext.b t0, %[acc]\n"			/* x0 * y0                     */
		     "sext.b t1, t3\n"
		     "mul    t2, t0, t1\n"
		     "srli   t0, %[acc], 8\n"		/* x1 * y1                     */
		     "sext.b t0, t0\n"
		     "srli   t1, t3, 8\n"
		     "sext.b t1, t1\n"
		     "mul    t0, t0, t1\n"
		     "add    t2, t2, t0\n"
		     "srli   t0, %[acc], 16\n"		/* x2 * y2                     */
		     "sext.b t0, t0\n"
		     "srli   t1, t3, 16\n"
		     "sext.b t1, t1\n"
		     "mul    t0, t0, t1\n"
		     "add    t2, t2, t0\n"
		     "srli   t0, %[acc], 24\n"		/* x3 * y3                     */
		     "sext.b t0, t0\n"
		     "srli   t1, t3, 24\n"
		     "sext.b t1, t1\n"
		     "mul    t0, t0, t1\n"
		     "add    t2, t2, t0\n"
		     "srai   t2, t2, 6\n"			/* scale down 				   */
		     "max    t2, t2, %[smin]\n"		/* saturate to int8    		   */
		     "min    t2, t2, %[smax]\n"
		     "add    %[acc], %[acc], t2\n"
		     "mul    %[acc], %[acc], %[k]\n"	/* scramble for the next round */
		     "addi   %[n], %[n], -1\n"
		     "bnez   %[n], 1b\n"
		     ".option pop\n"
		     : [acc] "+r"(acc), [n] "+r"(n)
		     : [k] "r"(k), [smin] "r"(smin), [smax] "r"(smax)
		     : "t0", "t1", "t2", "t3", "memory");
	return acc;
}

/* Each byte is slli to put its top bit at 63, then srai 56, and each clamp is a branch
 * and a move. 31 instructions plus one for a clamp that moves. */
static uint64_t
kern_dot8_base(uint64_t acc, uint64_t k, uint64_t n)
{
	uint64_t smin = (uint64_t)(int64_t)-128;
	uint64_t smax = 127ULL;

	asm volatile(".option push\n.option norvc\n"
		     "1:\n"
		     "mulhu t3, %[acc], %[k]\n"
		     "slli  t0, %[acc], 56\n"		/* x0 * y0                     */
		     "srai  t0, t0, 56\n"
		     "slli  t1, t3, 56\n"
		     "srai  t1, t1, 56\n"
		     "mul   t2, t0, t1\n"
		     "slli  t0, %[acc], 48\n"		/* x1 * y1                     */
		     "srai  t0, t0, 56\n"
		     "slli  t1, t3, 48\n"
		     "srai  t1, t1, 56\n"
		     "mul   t0, t0, t1\n"
		     "add   t2, t2, t0\n"
		     "slli  t0, %[acc], 40\n"		/* x2 * y2                     */
		     "srai  t0, t0, 56\n"
		     "slli  t1, t3, 40\n"
		     "srai  t1, t1, 56\n"
		     "mul   t0, t0, t1\n"
		     "add   t2, t2, t0\n"
		     "slli  t0, %[acc], 32\n"		/* x3 * y3                     */
		     "srai  t0, t0, 56\n"
		     "slli  t1, t3, 32\n"
		     "srai  t1, t1, 56\n"
		     "mul   t0, t0, t1\n"
		     "add   t2, t2, t0\n"
		     "srai  t2, t2, 6\n"
		     "bge   t2, %[smin], 2f\n"		/* max: keep t2 if it is >=    */
		     "mv    t2, %[smin]\n"
		     "2:\n"
		     "blt   t2, %[smax], 3f\n"		/* min: keep t2 if it is <     */
		     "mv    t2, %[smax]\n"
		     "3:\n"
		     "add   %[acc], %[acc], t2\n"
		     "mul   %[acc], %[acc], %[k]\n"
		     "addi  %[n], %[n], -1\n"
		     "bnez  %[n], 1b\n"
		     ".option pop\n"
		     : [acc] "+r"(acc), [n] "+r"(n)
		     : [k] "r"(k), [smin] "r"(smin), [smax] "r"(smax)
		     : "t0", "t1", "t2", "t3", "memory");
	return acc;
}

/* Q15 dot product of four 16-bit pairs, x from acc and y from acc ^ k: the products
 * sum in Q30 and the total is shifted back to Q15. The top pair needs only srai.
 * 25 instructions. */
static uint64_t
kern_q15_ext(uint64_t acc, uint64_t k, uint64_t n)
{
	asm volatile(".option push\n.option norvc\n" ZBB
		     "1:\n"
		     "xor    t3, %[acc], %[k]\n"	/* y vector                    */
		     "sext.h t0, %[acc]\n"		/* x0 * y0                     */
		     "sext.h t1, t3\n"
		     "mul    t2, t0, t1\n"
		     "srli   t0, %[acc], 16\n"		/* x1 * y1                     */
		     "srli   t1, t3, 16\n"
		     "sext.h t0, t0\n"
		     "sext.h t1, t1\n"
		     "mul    t0, t0, t1\n"
		     "add    t2, t2, t0\n"
		     "srli   t0, %[acc], 32\n"		/* x2 * y2                     */
		     "srli   t1, t3, 32\n"
		     "sext.h t0, t0\n"
		     "sext.h t1, t1\n"
		     "mul    t0, t0, t1\n"
		     "add    t2, t2, t0\n"
		     "srai   t0, %[acc], 48\n"		/* x3 * y3                     */
		     "srai   t1, t3, 48\n"
		     "mul    t0, t0, t1\n"
		     "add    t2, t2, t0\n"
		     "srai   t2, t2, 15\n"		/* Q30 -> Q15                  */
		     "add    %[acc], %[acc], t2\n"
		     "mul    %[acc], %[acc], %[k]\n"	/* scramble for the next round */
		     "addi   %[n], %[n], -1\n"
		     "bnez   %[n], 1b\n"
		     ".option pop\n"
		     : [acc] "+r"(acc), [n] "+r"(n)
		     : [k] "r"(k)
		     : "t0", "t1", "t2", "t3", "memory");
	return acc;
}

/* Each halfword is slli to put its top bit at 63, then srai 48. 27 instructions. */
static uint64_t
kern_q15_base(uint64_t acc, uint64_t k, uint64_t n)
{
	asm volatile(".option push\n.option norvc\n"
		     "1:\n"
		     "xor   t3, %[acc], %[k]\n"
		     "slli  t0, %[acc], 48\n"		/* x0 * y0                     */
		     "srai  t0, t0, 48\n"
		     "slli  t1, t3, 48\n"
		     "srai  t1, t1, 48\n"
		     "mul   t2, t0, t1\n"
		     "slli  t0, %[acc], 32\n"		/* x1 * y1                     */
		     "srai  t0, t0, 48\n"
		     "slli  t1, t3, 32\n"
		     "srai  t1, t1, 48\n"
		     "mul   t0, t0, t1\n"
		     "add   t2, t2, t0\n"
		     "slli  t0, %[acc], 16\n"		/* x2 * y2                     */
		     "srai  t0, t0, 48\n"
		     "slli  t1, t3, 16\n"
		     "srai  t1, t1, 48\n"
		     "mul   t0, t0, t1\n"
		     "add   t2, t2, t0\n"
		     "srai  t0, %[acc], 48\n"		/* x3 * y3                     */
		     "srai  t1, t3, 48\n"
		     "mul   t0, t0, t1\n"
		     "add   t2, t2, t0\n"
		     "srai  t2, t2, 15\n"
		     "add   %[acc], %[acc], t2\n"
		     "mul   %[acc], %[acc], %[k]\n"
		     "addi  %[n], %[n], -1\n"
		     "bnez  %[n], 1b\n"
		     ".option pop\n"
		     : [acc] "+r"(acc), [n] "+r"(n)
		     : [k] "r"(k)
		     : "t0", "t1", "t2", "t3", "memory");
	return acc;
}

static int
zbb(unsigned flags)
{
	const char *name = "Zbb (basic bit-manipulation)";
	struct hart_state *hs = hart_get_hstate_self();
	size_t present = 0;

	/* Run each op once under HS_FLAG_PROBING, so an absent instruction is stepped
	 * over (hs->error) instead of trapping for real. Value-independent. */
	for (size_t i = 0; i < ARRAY_SIZE(zbb_units); i++) {
		hs->error = 0;
		hart_set_flags(hs, HS_FLAG_PROBING);
		(void)zbb_units[i].fn(rand64(), rand64());
		hart_clear_flags(hs, HS_FLAG_PROBING);
		present += (hs->error == 0);
	}
	if (present == 0)
		return PROBE_ABSENT;
	if (present < ARRAY_SIZE(zbb_units))
		return PROBE_FAILED;		/* partial: fuzz/bench would trap for real */

	/* Pure probe: report what we support (the benchmark needs mcountinhibit). */
	if (!(flags & (PROBE_FUZZ | PROBE_BENCH)))
		return PROBE_FUZZ | (bench_available() ? PROBE_BENCH : 0);

	if (flags & PROBE_FUZZ) {
		uint64_t rounds = 0;
		int mism = 0;

		INF("Fuzzing %s (differential vs base-ISA), press 'q' to stop...\n", name);

		/* rand64() almost never returns zero, so check the zero results once. */
		for (size_t i = 0; i < ARRAY_SIZE(zbb_units); i++)
			if (!zbb_units[i].fn(0, 0) && ++mism <= 8)
				INF("  MISMATCH on zero: %s\n", zbb_units[i].name);

		while (1) {
			uint64_t a = rand64(), b = rand64();

			for (size_t i = 0; i < ARRAY_SIZE(zbb_units); i++)
				if (!zbb_units[i].fn(a, b) && ++mism <= 8)
					INF("  MISMATCH: %s (a=%#lx b=%#lx)\n",
					    zbb_units[i].name, a, b);
			if ((++rounds & 0xFFFFu) == 0) {
				int c = uart_getc();	/* non-blocking */
				if (c == 'q' || c == 'Q')
					break;
			}
		}
		INF("Fuzz done: %lu rounds, %d mismatches\n", rounds, mism);
		return mism ? PROBE_FAILED : 0;
	}

	if (!bench_available()) {
		INF("Zbb benchmark needs mcountinhibit -- unavailable.\n");
		return 0;
	}
	bench_pair("Hamming distance (cpop)", kern_popcnt_ext, kern_popcnt_base,
		   0x9E3779B97F4A7C15ULL, flags & PROBE_COMPACT);
	bench_pair("SHA Sigma0 (rori+roriw)", kern_sha_ext, kern_sha_base,
		   0, flags & PROBE_COMPACT);
	bench_pair("Data-dependent rotation (rol/ror)", kern_rc5_ext, kern_rc5_base,
		   0x9E3779B9ULL, flags & PROBE_COMPACT);
	bench_pair("Byte scan (orc.b+ctz)", kern_bscan_ext, kern_bscan_base,
		   0, flags & PROBE_COMPACT);
	bench_pair("Normalise (clz/clzw/ctzw)", kern_norm_ext, kern_norm_base,
		   0x9E3779B97F4A7C15ULL, flags & PROBE_COMPACT);	/* k must be odd */
	bench_pair("Keccak theta (rori)", kern_theta_ext, kern_theta_base,
		   0x9E3779B97F4A7C15ULL, flags & PROBE_COMPACT);
	bench_pair("Keccak chi (andn)", kern_chi_ext, kern_chi_base,
		   0x9E3779B97F4A7C15ULL, flags & PROBE_COMPACT);
	bench_pair("Internet checksum (zext.h)", kern_csum_ext, kern_csum_base,
		   0x9E3779B97F4A7C15ULL, flags & PROBE_COMPACT);	/* k must be odd */
	bench_pair("Dot product (sext.b+max/min)", kern_dot8_ext, kern_dot8_base,
		   0x9E3779B97F4A7C15ULL, flags & PROBE_COMPACT);	/* k must be odd */
	bench_pair("Q15 dot product (sext.h)", kern_q15_ext, kern_q15_base,
		   0x9E3779B97F4A7C15ULL, flags & PROBE_COMPACT);	/* k must be odd */
	return 0;
}
REGISTER_HART_UNPRIV("Zbb (basic bit-manipulation)", zbb);
