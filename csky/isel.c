#include "all.h"

/* allocations of this many bytes or more are dynamic */
#define BIGSLOT (1 << 20)

/* A load/store machine: constants go through a register
 * unless the instruction has an immediate form, and the
 * address of a local is taken into a register unless it is
 * the address of a load or store (which keeps the slot).
 * Comparisons stay as they are, emit.c materializes them.
 */

static int
rslot(Ref r, Fn *fn)
{
	if (rtype(r) != RTmp)
		return -1;
	return fn->tmp[r.val].slot;
}

static void
fixarg(Ref *r, Fn *fn)
{
	Ref r0, r1;
	int s;

	r0 = r1 = *r;
	s = rslot(r0, fn);
	if (s != -1) {
		r1 = newtmp("isel", Kw, fn);
		emit(Oaddr, Kw, r1, SLOT(s), R);
	} else if (rtype(r0) == RCon) {
		r1 = newtmp("isel", Kw, fn);
		emit(Ocopy, Kw, r1, r0, R);
	}
	*r = r1;
}

/* whether the constant r fits the immediate of op's second
 * operand, as emit.c writes it */
static int
imm(int op, Ref r, Fn *fn)
{
	int64_t v;
	int32_t x;
	int k, c;

	if (rtype(r) != RCon || fn->con[r.val].type != CBits)
		return 0;
	v = fn->con[r.val].bits.i;
	x = v;
	switch (op) {
	case Oadd:
	case Osub:
		return x >= -4096 && x <= 4096;
	case Oand:
	case Oxor:
		return x >= 0 && x <= 4095;
	case Oor:
		return x >= 0 && x <= 0xffff;
	case Oshl:
	case Oshr:
	case Osar:
		return 1;
	}
	if (iscmp(op, &k, &c))
		return (c == Cieq || c == Cine) && x >= 0 && x <= 0xffff;
	return 0;
}

static void
selalloc(Ins i, Fn *fn)
{
	Ref r0, r1, size, addr;
	int al;

	al = 4 << (i.op - Oalloc4);
	fn->dynalloc = 1;
	/* sp is only word aligned: round the address up */
	addr = i.to;
	if (al > 4) {
		r0 = newtmp("isel", Kw, fn);
		r1 = newtmp("isel", Kw, fn);
		addr = newtmp("isel", Kw, fn);
		emit(Oand, Kw, i.to, r1, r0);
		emit(Ocopy, Kw, r0, getcon(-al, fn), R);
		emit(Oadd, Kw, r1, addr, getcon(al - 1, fn));
	}
	/* size = (n + al - 1 + 3) & -4 */
	size = newtmp("isel", Kw, fn);
	emit(Osalloc, Kw, addr, size, R);
	if (rtype(i.arg[0]) == RCon) {
		int64_t n;

		n = fn->con[i.arg[0].val].bits.i;
		if (n < 0 || n > INT32_MAX - 32)
			err("invalid alloc size %"PRId64, n);
		emit(Ocopy, Kw, size, getcon((n + al - 1 + 3) & -4, fn), R);
	} else {
		r0 = newtmp("isel", Kw, fn);
		r1 = newtmp("isel", Kw, fn);
		emit(Oand, Kw, size, r0, r1);
		emit(Ocopy, Kw, r1, getcon(-4, fn), R);
		emit(Oadd, Kw, r0, i.arg[0], getcon(al - 1 + 3, fn));
		if (rslot(i.arg[0], fn) != -1)
			err("unlikely alloc argument in %s", fn->name);
	}
}

static void
sel(Ins i, Fn *fn)
{
	Ins *i1;
	Ref r;
	int k, c, n, keep;

	if (rtype(i.to) == RTmp)
	if (!isreg(i.to) && !isreg(i.arg[0]) && !isreg(i.arg[1]))
	if (fn->tmp[i.to.val].nuse == 0) {
		chuse(i.arg[0], -1, fn);
		chuse(i.arg[1], -1, fn);
		return;
	}
	if (isalloc(i.op)) {
		selalloc(i, fn);
		return;
	}
	if (i.op == Onop)
		return;
	if (i.op == Odbgloc || i.op == Osalloc) {
		emiti(i);
		return;
	}
	/* a constant first operand of a commutative operation
	 * or an equality goes second */
	if (rtype(i.arg[0]) == RCon && rtype(i.arg[1]) == RTmp
	&& (i.op == Oadd || i.op == Oand || i.op == Oor || i.op == Oxor
	 || i.op == Omul
	 || (iscmp(i.op, &k, &c) && (c == Cieq || c == Cine)))) {
		r = i.arg[0];
		i.arg[0] = i.arg[1];
		i.arg[1] = r;
	}
	emiti(i);
	i1 = curi; /* fixarg() moves curi */
	for (n=0; n<2; n++) {
		r = i1->arg[n];
		if (req(r, R))
			continue;
		keep = 0;
		if (isload(i.op) && n == 0)
			keep = rtype(r) != RCon;
		else if (isstore(i.op) && n == 1)
			keep = rtype(r) != RCon;
		else if (i.op == Ocopy || i.op == Oaddr)
			keep = rtype(r) == RCon || rtype(r) == RSlot;
		else if (i.op == Ocall && n == 0)
			keep = rtype(r) == RCon && fn->con[r.val].type == CAddr;
		else if (i.op == Ocall)
			keep = 1;
		else if (n == 1)
			keep = imm(i.op, r, fn);
		if (keep && rslot(r, fn) != -1 && (isload(i.op) || isstore(i.op)))
			i1->arg[n] = SLOT(rslot(r, fn));
		else if (keep && rslot(r, fn) == -1)
			continue;
		else
			fixarg(&i1->arg[n], fn);
	}
}

void
csky_isel(Fn *fn)
{
	Blk *b, **sb;
	Ins *i;
	Phi *p;
	uint a;
	int n, al;
	int64_t sz;

	/* 64-bit integers (and doubles) as pairs of words */
	i386_long(fn);

	/* assign slots to fast allocs */
	b = fn->start;
	for (al=Oalloc, n=4; al<=Oalloc1; al++, n*=2)
		for (i=b->ins; i<&b->ins[b->nins]; i++)
			if (i->op == al) {
				if (rtype(i->arg[0]) != RCon)
					break;
				sz = fn->con[i->arg[0].val].bits.i;
				if (sz < 0)
					err("invalid alloc size %"PRId64, sz);
				/* the frame is only word aligned: an
				 * over-aligned alloc stays dynamic */
				if (sz >= BIGSLOT || n > 4)
					continue;
				sz = (sz + 3) & -4;
				sz /= 4;
				if (sz > INT_MAX/8 - fn->slot)
					die("alloc too large");
				fn->tmp[i->to.val].slot = fn->slot;
				fn->slot += sz;
				*i = (Ins){.op = Onop};
			}

	for (b=fn->start; b; b=b->link) {
		if (b->jmp.type == Jjtab)
			die("jtab is not supported on csky");
		curi = &insb[NIns];
		for (sb=(Blk*[3]){b->s1, b->s2, 0}; *sb; sb++)
			for (p=(*sb)->phi; p; p=p->link) {
				for (a=0; p->blk[a] != b; a++)
					assert(a+1 < p->narg);
				if (rslot(p->arg[a], fn) != -1)
					fixarg(&p->arg[a], fn);
			}
		if (b->jmp.type == Jjnz) {
			if (rslot(b->jmp.arg, fn) != -1
			|| rtype(b->jmp.arg) == RCon)
				fixarg(&b->jmp.arg, fn);
		}
		for (i=&b->ins[b->nins]; i!=b->ins;)
			sel(*--i, fn);
		idup(b, curi, &insb[NIns]-curi);
	}

	if (debug['I']) {
		fprintf(stderr, "\n> After instruction selection:\n");
		printfn(fn, stderr);
	}
}
