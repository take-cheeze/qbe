#include "all.h"

/* Copies larger than this are a call to memmove. Expanded, each 8-byte word costs three temporaries, and the
 * liveness and spill sets are sized by the temporaries of the function: a 512 KB copy (the [u8; N] results of
 * the hex crate) made 196k temporaries in four blocks, and QBE ran out of memory. */
#define BLITMAX 128

/* T.strict: the temporaries known to hold word aligned addresses,
 * the fixed allocations and the word offsets from them */
static char *walign;
static int nwalign;

static int
isaligned(Ref r)
{
	return rtype(r) == RTmp && r.val < (uint)nwalign && walign[r.val];
}

static void
fillwalign(Fn *fn)
{
	Blk *b;
	Ins *i;
	int64_t v;
	uint n;

	nwalign = fn->ntmp;
	walign = vnew(nwalign, 1, PFn);
	memset(walign, 0, nwalign);
	for (n=0; n<fn->nblk; n++) {
		b = fn->rpo[n];
		for (i=b->ins; i<&b->ins[b->nins]; i++) {
			if (rtype(i->to) != RTmp)
				continue;
			if (isalloc(i->op) || (i->op == Oaddr && rtype(i->arg[0]) == RSlot)
			|| (i->op == Ocopy && isaligned(i->arg[0]))
			|| (i->op == Oadd && isaligned(i->arg[0])
			 && isconbits(fn, i->arg[1], &v) && (v & 3) == 0))
				walign[i->to.val] = 1;
		}
	}
}

static void
blit(Ref sd[2], int sz, Fn *fn)
{
	struct { int st, ld, cls, size; } *p, *q, tbl[] = {
		{ Ostorel, Oload,   Kl, 8 },
		{ Ostorew, Oload,   Kw, 4 },
		{ Ostoreh, Oloaduh, Kw, 2 },
		{ Ostoreb, Oloadub, Kw, 1 }
	};
	Con c;
	Ref r, r1, ro;
	int off, fwd, n;

	fwd = sz >= 0;
	sz = abs(sz);
	if (sz > BLITMAX && T.blitcall) {
		/* A call to memmove, not memcpy: sz is negative for an overlapping backward copy, and memmove covers both.
		 * The arguments go in the first three integer argument registers (CALL: ni = 3 in bits 4 to 7, and the
		 * result register bit 0, as selcall gives a void call). The copy from the result register right after the
		 * call is what spill looks for to know the argument registers are live over the call. emit() fills the
		 * block backwards, so the copies are emitted last to first. */
		memset(&c, 0, sizeof c);
		c.type = CAddr;
		c.sym.id = intern("memmove");
		r = newtmp("blt", Kptr, fn);
		emit(Ocopy, Kw, R, TMP(T.gpr0), R);
		emit(Ocall, Kw, R, newcon(&c, fn), CALL(3 << 4 | 1));
		emit(Ocopy, Kptr, TMP(T.rsave[2]), r, R);
		emit(Ocopy, Kptr, TMP(T.rsave[1]), sd[0], R);
		emit(Ocopy, Kptr, TMP(T.rsave[0]), sd[1], R);
		emit(Ocopy, Kptr, r, getcon(sz, fn), R);
		fn->leaf = 0;
		return;
	}
	off = fwd ? sz : 0;
	/* a 32-bit target copies by words: it has no l class */
	p = T.ptr32 ? tbl+1 : tbl;
	if (T.strict && !(isaligned(sd[0]) && isaligned(sd[1])))
		p = tbl+3;
	/* a strict target copying forwards from the top takes the odd
	 * bytes at the end first, so that each word is at a multiple of
	 * its size */
	if (T.strict && fwd && p != tbl+3)
		for (n=1; n<=2; n*=2)
			if (sz & n) {
				q = n == 1 ? tbl+3 : tbl+2;
				off -= n;
				sz -= n;
				r = newtmp("blt", q->cls, fn);
				r1 = newtmp("blt", Kptr, fn);
				ro = getcon(off, fn);
				emit(q->st, 0, R, r, r1);
				emit(Oadd, Kptr, r1, sd[1], ro);
				r1 = newtmp("blt", Kptr, fn);
				emit(q->ld, q->cls, r, r1, R);
				emit(Oadd, Kptr, r1, sd[0], ro);
			}
	for (; sz; p++)
		for (n=p->size; sz>=n; sz-=n) {
			off -= fwd ? n : 0;
			r = newtmp("blt", p->cls, fn);
			r1 = newtmp("blt", Kptr, fn);
			ro = getcon(off, fn);
			emit(p->st, 0, R, r, r1);
			emit(Oadd, Kptr, r1, sd[1], ro);
			r1 = newtmp("blt", Kptr, fn);
			emit(p->ld, p->cls, r, r1, R);
			emit(Oadd, Kptr, r1, sd[0], ro);
			off += fwd ? 0 : n;
		}
}

static int
ulog2_tab64[64] = {
	63,  0,  1, 41, 37,  2, 16, 42,
	38, 29, 32,  3, 12, 17, 43, 55,
	39, 35, 30, 53, 33, 21,  4, 23,
	13,  9, 18,  6, 25, 44, 48, 56,
	62, 40, 36, 15, 28, 31, 11, 54,
	34, 52, 20, 22,  8,  5, 24, 47,
	61, 14, 27, 10, 51, 19,  7, 46,
	60, 26, 50, 45, 59, 49, 58, 57,
};

static int
ulog2(uint64_t pow2)
{
	return ulog2_tab64[(pow2 * 0x5b31ab928877a7e) >> 58];
}

static int
ispow2(uint64_t v)
{
	return v && (v & (v - 1)) == 0;
}

static void
ins(Ins **pi, int *new, Blk *b, Fn *fn)
{
	ulong ni;
	Con *c;
	Ins *i;
	Ref r;
	int n;

	i = *pi;
	/* simplify more instructions here;
	 * copy 0 into xor, bit rotations,
	 * etc. */
	switch (i->op) {
	case Oblit1:
		assert(i > b->ins);
		assert((i-1)->op == Oblit0);
		if (!*new) {
			curi = &insb[NIns];
			ni = &b->ins[b->nins] - (i+1);
			curi -= ni;
			icpy(curi, i+1, ni);
			*new = 1;
		}
		blit((i-1)->arg, rsval(i->arg[0]), fn);
		*pi = i-1;
		return;
	case Oudiv:
	case Ourem:
		r = i->arg[1];
		if (KBASE(i->cls) == 0)
		if (rtype(r) == RCon) {
			c = &fn->con[r.val];
			if (c->type == CBits)
			if (ispow2(c->bits.i)) {
				n = ulog2(c->bits.i);
				if (i->op == Ourem) {
					i->op = Oand;
					i->arg[1] = getcon((1ull<<n) - 1, fn);
				} else {
					i->op = Oshr;
					i->arg[1] = getcon(n, fn);
				}
			}
		}
		break;
	}
	if (*new)
		emiti(*i);
}

void
simpl(Fn *fn)
{
	Blk *b;
	Ins *i;
	int new;

	if (T.strict)
		fillwalign(fn);
	for (b=fn->start; b; b=b->link) {
		new = 0;
		for (i=&b->ins[b->nins]; i!=b->ins;) {
			--i;
			ins(&i, &new, b, fn);
		}
		if (new)
			idup(b, curi, &insb[NIns]-curi);
	}
}
