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
		/* andni takes the complement */
		return (x >= 0 && x <= 4095) || (~x >= 0 && ~x <= 4095);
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
		switch (c) {
		case Cieq:
		case Cine:
			return x >= 0 && x <= 0xffff;
		/* cmplti and cmphsi take 1 to 65536 */
		case Cislt:
		case Cisge:
			return x >= 1 && x <= 65536;
		case Cisle:
		case Cisgt:
			return x >= 0 && x <= 65535;
		case Ciult:
		case Ciuge:
			return (uint32_t)x >= 1 && (uint32_t)x <= 65536;
		case Ciule:
		case Ciugt:
			return (uint32_t)x <= 65535;
		}
	return 0;
}

/* Address folding.  The offsets of a load or store go into
 * the instruction, and the addresses of fast locals and of
 * symbols are computed again at each use: a register holding
 * one across calls costs more than the addi or lrw. */

enum { VNone, VFrame, VSym, VReg };

typedef struct {
	int kind;
	Ref base;    /* VReg: the temporary the offset is added to */
	int32_t off; /* VFrame: from r8; VReg: from base */
	Con con;     /* VSym: the symbol and offset */
} Val;

static Val *val;
static int nval;

static int
accsize(int op)
{
	switch (op) {
	case Ostorew: case Oload: case Oloadsw: case Oloaduw:
		return 4;
	case Ostoreh: case Oloadsh: case Oloaduh:
		return 2;
	}
	return 1;
}

static int
offok(int64_t off, int sz)
{
	return off >= 0 && off % sz == 0 && off <= 4095 * sz;
}

static int
isaddrarg(Ins *i, int n)
{
	return (isload(i->op) && n == 0) || (isstore(i->op) && n == 1);
}

static Val
valof(Ref r, Fn *fn)
{
	Val v;
	int s;

	memset(&v, 0, sizeof v);
	if (rtype(r) == RCon) {
		if (fn->con[r.val].type == CAddr) {
			v.kind = VSym;
			v.con = fn->con[r.val];
		}
	} else if (rtype(r) == RTmp && r.val >= Tmp0) {
		s = fn->tmp[r.val].slot;
		if (s >= 0) {
			v.kind = VFrame;
			v.off = 4 * s;
		} else if ((int)r.val < nval)
			v = val[r.val];
	}
	return v;
}

static void
findvals(Fn *fn)
{
	Blk *b;
	Ins *i;
	Val v;
	int64_t c;
	uint n;
	int k;

	nval = fn->ntmp;
	val = emalloc(nval * sizeof val[0]);
	for (n=0; n<fn->nblk; n++) {
		b = fn->rpo[n];
		for (i=b->ins; i<&b->ins[b->nins]; i++) {
			if (rtype(i->to) != RTmp || i->to.val < Tmp0
			|| i->cls != Kw)
				continue;
			c = 0;
			k = 0;
			if (i->op == Oaddr && rtype(i->arg[0]) == RSlot
			&& rsval(i->arg[0]) >= 0) {
				val[i->to.val] = (Val){.kind = VFrame,
					.off = 4 * rsval(i->arg[0])};
				continue;
			}
			if (i->op == Ocopy)
				v = valof(i->arg[0], fn);
			else if (i->op == Oadd && isconbits(fn, i->arg[1], &c))
				k = 1, v = valof(i->arg[0], fn);
			else if (i->op == Oadd && isconbits(fn, i->arg[0], &c))
				k = 1, v = valof(i->arg[1], fn);
			else if (i->op == Osub && isconbits(fn, i->arg[1], &c))
				k = 1, c = -c, v = valof(i->arg[0], fn);
			else
				continue;
			c = (int32_t)c;
			if (v.kind == VNone) {
				/* an offset from a temporary: folded
				 * where only loads and stores use it */
				Ref a;

				if (!k || c < 0)
					continue;
				a = rtype(i->arg[0]) == RTmp ? i->arg[0] : i->arg[1];
				if (rtype(a) != RTmp || a.val < Tmp0
				|| fn->tmp[a.val].slot != -1)
					continue;
				v.kind = VReg;
				v.base = a;
				v.off = c;
			} else if (v.kind == VSym)
				v.con.bits.i += c;
			else
				v.off += c;
			val[i->to.val] = v;
		}
	}
}

/* whether every use of t is the address of a load or store
 * that takes the offset */
static int
onlyaddr(uint t, int32_t off, Fn *fn)
{
	Use *u;
	Ins *i;
	int n;

	for (u=fn->tmp[t].use; u<&fn->tmp[t].use[fn->tmp[t].nuse]; u++) {
		if (u->type != UIns)
			return 0;
		i = u->u.ins;
		for (n=0; n<2; n++)
			if (req(i->arg[n], TMP(t))
			&& (!isaddrarg(i, n) || !offok(off, accsize(i->op))))
				return 0;
	}
	return 1;
}

/* base + (index << shift), for ldr and str */
typedef struct {
	Ref base, index;
	int shift;
} Sum;

/* the sums a load or store can take as its address: an add of
 * two temporaries only loads and stores use, with a shift or a
 * multiply by up to 8 on one side.  base is R for the rest. */
static Sum *
findsums(Fn *fn)
{
	Sum *sum, *scaled, x;
	Blk *b;
	Ins *i;
	Ref a0, a1;
	int64_t c;
	uint n, t;
	int k;

	sum = emalloc(nval * sizeof sum[0]);
	scaled = emalloc(nval * sizeof scaled[0]);
	for (n=0; n<fn->nblk; n++) {
		b = fn->rpo[n];
		for (i=b->ins; i<&b->ins[b->nins]; i++) {
			if (rtype(i->to) != RTmp || i->to.val < Tmp0
			|| i->to.val >= (uint)nval || i->cls != Kw)
				continue;
			t = i->to.val;
			a0 = i->arg[0];
			a1 = i->arg[1];
			if ((i->op == Oshl || i->op == Omul)
			&& rtype(a0) == RTmp && a0.val >= Tmp0
			&& fn->tmp[a0.val].slot == -1
			&& isconbits(fn, a1, &c)) {
				k = -1;
				if (i->op == Oshl && c >= 0 && c <= 3)
					k = c;
				if (i->op == Omul)
					k = c == 2 ? 1 : c == 4 ? 2 : c == 8 ? 3 : -1;
				if (k >= 0)
					scaled[t] = (Sum){.index = a0, .shift = k};
			}
			if (i->op != Oadd || val[t].kind != VNone
			|| rtype(a0) != RTmp || a0.val < Tmp0
			|| rtype(a1) != RTmp || a1.val < Tmp0
			|| !onlyaddr(t, 0, fn))
				continue;
			x = (Sum){.base = a0, .index = a1};
			if ((int)a1.val < nval && req(scaled[a1.val].index, R)) {
				if ((int)a0.val < nval
				&& !req(scaled[a0.val].index, R))
					x = (Sum){a1, scaled[a0.val].index,
						scaled[a0.val].shift};
			} else if ((int)a1.val < nval)
				x = (Sum){a0, scaled[a1.val].index,
					scaled[a1.val].shift};
			sum[t] = x;
		}
	}
	free(scaled);
	return sum;
}

/* the register the frame is addressed from */
#define FP(fn) TMP((fn)->usefp ? R8 : SP)

static Ref
mem(Ref base, int64_t off, Fn *fn)
{
	Mem *m;

	vgrow(&fn->mem, ++fn->nmem);
	m = &fn->mem[fn->nmem-1];
	memset(m, 0, sizeof *m);
	m->base = base;
	m->offset.type = CBits;
	m->offset.bits.i = off;
	return MEM(fn->nmem-1);
}

/* the operand to use for r, computed (before what is emitted
 * next: emit() goes backwards) if it has to be */
static Ref
remat(Ref r, Fn *fn)
{
	Val v;
	Ref t;

	if (rtype(r) != RTmp || (int)r.val >= nval)
		return r;
	v = val[r.val];
	if (fn->tmp[r.val].slot != -1)
		return r;
	if (v.kind == VFrame) {
		t = newtmp("isel", Kw, fn);
		emit(Oadd, Kw, t, FP(fn), getcon(v.off, fn));
		return t;
	}
	if (v.kind == VSym) {
		t = newtmp("isel", Kw, fn);
		emit(Ocopy, Kw, t, newcon(&v.con, fn), R);
		return t;
	}
	return r;
}

/* the register for one side of a sum: the address of a local
 * or a symbol is computed here */
static Ref
part(Ref r, int isbase, Fn *fn)
{
	Val v;
	Ref t;

	v = valof(r, fn);
	if (v.kind != VFrame)
		return remat(r, fn);
	if (isbase && v.off == 0)
		return FP(fn);
	t = newtmp("isel", Kw, fn);
	emit(Oadd, Kw, t, FP(fn), getcon(v.off, fn));
	return t;
}

/* emits the load or store i with its address folded; returns
 * 0 when there is nothing to fold */
static int
foldaddr(Ins i, int n, char *folded, Sum *sum, Fn *fn)
{
	Val v;
	Ref a, t;
	int sz;
	Con c;
	Ins *p;

	a = i.arg[n];
	sz = accsize(i.op);
	v = valof(a, fn);
	if (rtype(a) == RTmp && a.val >= Tmp0 && (int)a.val < nval
	&& !req(sum[a.val].base, R)) {
		Sum x;
		Ref r, m;

		x = sum[a.val];
		i.arg[n] = mem(x.base, 0, fn);
		fn->mem[i.arg[n].val].index = x.index;
		fn->mem[i.arg[n].val].scale = 1 << x.shift;
		emiti(i);
		p = curi;
		p->arg[!n] = remat(p->arg[!n], fn);
		m = p->arg[n];
		/* a local at r8 is r8 itself; an index is never sp */
		r = part(x.base, 1, fn);
		fn->mem[m.val].base = r;
		r = part(x.index, 0, fn);
		fn->mem[m.val].index = r;
		return 1;
	}
	if (v.kind == VFrame && offok(v.off, sz))
		i.arg[n] = mem(FP(fn), v.off, fn);
	else if (v.kind == VReg && folded[a.val])
		i.arg[n] = mem(v.base, v.off, fn);
	else if (v.kind == VSym && offok(v.con.bits.i, sz)) {
		/* the address of the symbol alone, so that the
		 * literal is shared */
		c = v.con;
		c.bits.i = 0;
		t = newtmp("isel", Kw, fn);
		i.arg[n] = mem(t, v.con.bits.i, fn);
		emiti(i);
		p = curi;
		p->arg[!n] = remat(p->arg[!n], fn);
		emit(Ocopy, Kw, t, newcon(&c, fn), R);
		return 1;
	} else
		return 0;
	/* emiti() first: what remat() emits runs before */
	emiti(i);
	p = curi;
	p->arg[!n] = remat(p->arg[!n], fn);
	return 1;
}

static void
addrfold(Fn *fn)
{
	Blk *b, **sb;
	Ins *i, *i1;
	Phi *p;
	char *folded;
	Sum *sum;
	Mem *m;
	uint t, a;
	int n;

	filluse(fn);
	findvals(fn);
	sum = findsums(fn);
	folded = emalloc(nval);
	for (t=Tmp0; t<(uint)nval; t++)
		if (val[t].kind == VReg)
			folded[t] = onlyaddr(t, val[t].off, fn);
	for (b=fn->start; b; b=b->link) {
		curi = &insb[NIns];
		for (sb=(Blk*[3]){b->s1, b->s2, 0}; *sb; sb++)
			for (p=(*sb)->phi; p; p=p->link) {
				for (a=0; p->blk[a] != b; a++)
					assert(a+1 < p->narg);
				p->arg[a] = remat(p->arg[a], fn);
			}
		b->jmp.arg = remat(b->jmp.arg, fn);
		for (i=&b->ins[b->nins]; i!=b->ins;) {
			--i;
			if (isload(i->op) && foldaddr(*i, 0, folded, sum, fn))
				continue;
			if (isstore(i->op) && foldaddr(*i, 1, folded, sum, fn))
				continue;
			emiti(*i);
			i1 = curi;
			/* definitions of addresses are kept as they are:
			 * they are dead once their uses are rewritten */
			if (rtype(i->to) == RTmp && i->to.val < (uint)nval
			&& val[i->to.val].kind != VNone)
				continue;
			for (n=0; n<2; n++)
				if (!isalloc(i->op))
					i1->arg[n] = remat(i1->arg[n], fn);
		}
		idup(b, curi, &insb[NIns]-curi);
	}
	free(sum);
	free(folded);
	free(val);
	val = 0;
	nval = 0;
	filluse(fn);
	/* filluse() does not see the registers of memory operands */
	for (b=fn->start; b; b=b->link)
		for (i=b->ins; i<&b->ins[b->nins]; i++)
			for (n=0; n<2; n++)
				if (rtype(i->arg[n]) == RMem) {
					m = &fn->mem[i->arg[n].val];
					chuse(m->base, +1, fn);
					chuse(m->index, +1, fn);
				}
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
	if (rtype(i.arg[0]) == RCon && rtype(i.arg[1]) == RTmp
	&& iscmp(i.op, &k, &c)) {
		r = i.arg[0];
		i.arg[0] = i.arg[1];
		i.arg[1] = r;
		i.op = Ocmpw + cmpop(c);
	}
	if (i.op == Omul && rtype(i.arg[1]) == RCon
	&& fn->con[i.arg[1].val].type == CBits) {
		int64_t v;

		v = fn->con[i.arg[1].val].bits.i & 0xffffffff;
		if (v > 1 && (v & (v - 1)) == 0) {
			for (n=0; (v >>= 1); n++)
				;
			i.op = Oshl;
			i.arg[1] = getcon(n, fn);
		}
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

/* the comparison the block's branch tests goes last, where the
 * branch takes C: nothing after it in the block can change the
 * values it reads */
static void
sinkcmp(Blk *b, Fn *fn)
{
	Ins *i, x;
	int k, c;

	if (b->jmp.type != Jjnz || rtype(b->jmp.arg) != RTmp
	|| fn->tmp[b->jmp.arg.val].nuse != 1)
		return;
	for (i=&b->ins[b->nins]; i>b->ins;)
		if (req((--i)->to, b->jmp.arg)) {
			if (!iscmp(i->op, &k, &c)
			|| (rtype(i->arg[0]) == RTmp && i->arg[0].val < Tmp0)
			|| (rtype(i->arg[1]) == RTmp && i->arg[1].val < Tmp0))
				return;
			x = *i;
			memmove(i, i+1, (&b->ins[b->nins] - (i+1)) * sizeof x);
			b->ins[b->nins-1] = x;
			return;
		}
}

/* whether r8 has to hold the frame: sp moves (an alloc left dynamic),
 * something finds the frame by it (a landing pad) or takes all the
 * registers (__builtin_setjmp) */
static int
needfp(Fn *fn)
{
	Blk *b;
	Ins *i;
	char *nm;

	if (fn->eh_lp || (fn->ehtab && (fn->nehpad || fn->nehspec))
	|| fn->dynalloc)
		return 1;
	for (b=fn->start; b; b=b->link)
		for (i=b->ins; i<&b->ins[b->nins]; i++) {
			if (i->op == Osalloc || isalloc(i->op))
				return 1;
			if (i->op == Ocall && rtype(i->arg[0]) == RCon
			&& fn->con[i->arg[0].val].type == CAddr) {
				nm = str(fn->con[i->arg[0].val].sym.id);
				if (strcmp(nm, "__pathb_bsetjmp") == 0
				|| strcmp(nm, "__pathb_unwind_init") == 0)
					return 1;
			}
		}
	return 0;
}

void
csky_isel(Fn *fn)
{
	Blk *b, **sb;
	Ins *i;
	Phi *p;
	uint a;
	int n, al, k, c;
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

	/* what is left of the allocs is dynamic; without a frame pointer
	 * r8 is one more register to allocate */
	fn->usefp = needfp(fn);
	T.rglob = fn->usefp ? BIT(R8) | BIT(SP) : BIT(SP);
	T.nrglob = fn->usefp ? 2 : 1;

	addrfold(fn);

	for (b=fn->start; b; b=b->link) {
		curi = &insb[NIns];
		for (sb=(Blk*[3]){b->s1, b->s2, 0}; *sb; sb++)
			for (p=(*sb)->phi; p; p=p->link) {
				for (a=0; p->blk[a] != b; a++)
					assert(a+1 < p->narg);
				if (rslot(p->arg[a], fn) != -1)
					fixarg(&p->arg[a], fn);
			}
		sinkcmp(b, fn);
		/* a comparison only the branch after it uses leaves
		 * its result in C: nothing emitted past here changes it */
		if (b->jmp.type == Jjnz && rtype(b->jmp.arg) == RTmp) {
			for (i=&b->ins[b->nins]; i>b->ins && (i-1)->op == Onop;)
				i--;
			if (i > b->ins && req((i-1)->to, b->jmp.arg)
			&& iscmp((i-1)->op, &k, &c)
			&& fn->tmp[b->jmp.arg.val].nuse == 1) {
				if (rtype((i-1)->arg[0]) == RCon)
					c = cmpop(c);
				(i-1)->to = R;
				b->jmp.type = Jjf + c;
				b->jmp.arg = R;
			}
		}
		if (b->jmp.type == Jjnz || b->jmp.type == Jjtab) {
			if (rslot(b->jmp.arg, fn) != -1
			|| rtype(b->jmp.arg) == RCon)
				fixarg(&b->jmp.arg, fn);
		}
		for (i=&b->ins[b->nins]; i!=b->ins;)
			sel(*--i, fn);
		idup(b, curi, &insb[NIns]-curi);
	}

	hoistcon(fn);

	if (debug['I']) {
		fprintf(stderr, "\n> After instruction selection:\n");
		printfn(fn, stderr);
	}
}
