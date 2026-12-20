#include "../all.h"

enum CskyReg {
	/* caller-save */
	R0 = RXX+1, R1, R2, R3, R12,
	/* callee-save */
	R4, R5, R6, R7, R9, R10, R11,
	/* globally live: the frame pointer and sp */
	R8, SP,

	NGPR = SP - R0 + 1,
	NGPS = R12 - R0 + 1,
	NCLR = R11 - R4 + 2, /* and r8 */
};
MAKESURE(csky_reg_not_tmp, SP < (int)Tmp0);

/* r13 is the emitter's scratch register and r15 the link
 * register: neither is allocated.  The frame is addressed
 * from r8, which is sp after the prologue, so that all the
 * offsets are positive (ld.w has no negative ones).
 *
 * Slots: s >= 0 is the local word at r8 + 4*s; s <= -2 is
 * the incoming argument word -s-6 (negative ones are the
 * registers a variadic function stored below them).
 */
#define ARGSLOT(k) SLOT(-(6 + (k)))
#define SLOTARG(s) (-(s) - 6)

/* abi.c */
extern int csky_rsave[];
extern int csky_rclob[];
bits csky_retregs(Ref, int[2]);
bits csky_argregs(Ref, int[2]);
void csky_abi0(Fn *);
void csky_abi(Fn *);

/* isel.c */
void csky_isel(Fn *);

/* emit.c */
void csky_emitfn(Fn *, FILE *);

/* ../i386/long.c: 64-bit integers as pairs of words */
void i386_long(Fn *);
