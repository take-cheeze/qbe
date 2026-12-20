#include "all.h"

static int
csky_memargs(int op)
{
	(void)op;
	return 0;
}

/* C-SKY CK803, ABI v2, little endian, soft float: 32-bit
 * pointers of class w; s and d values are words and pairs
 * of words, computed by libgcc; no unaligned accesses
 */
#define CSKY_TARGET \
	.gpr0 = R0, \
	.ngpr = NGPR, \
	.fpr0 = SP + 1, \
	.nfpr = 0, \
	.rglob = BIT(R8) | BIT(SP), \
	.nrglob = 2, \
	.rsave = csky_rsave, \
	.nrsave = {NGPS, 0}, \
	.retregs = csky_retregs, \
	.argregs = csky_argregs, \
	.memargs = csky_memargs, \
	.abi0 = csky_abi0, \
	.abi1 = csky_abi, \
	.isel = csky_isel, \
	.emitfn = csky_emitfn, \
	.emitfin = elf_emitfin, \
	.asloc = ".L", \
	.ptr32 = 1, \
	.strict = 1, \
	.align4 = 1, \
	.emutls = 1, \
	.keephint = 1, \
	.blitcall = 1

Target T_csky = {
	.name = "csky",
	CSKY_TARGET
};

/* CK803 with an FPU (ck803ef): the same ABI, floats in the
 * general registers; emit.c moves them to vr0 and vr1 to
 * compute on them */
Target T_csky_fpu = {
	.name = "csky_fpu",
	.hardfp = 1,
	CSKY_TARGET
};
