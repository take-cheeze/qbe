#include "all.h"

/* The C-SKY ABI v2 with soft float, as csky-elf-gcc does it
 * for ck803:
 *
 * - the arguments are one array of words, the first four in
 *   r0-r3 and the rest on the stack; a long, a double or an
 *   aggregate takes the next words whatever their parity,
 *   and may be split between the registers and the stack
 * - a value of at most 8 bytes, aggregates included, is
 *   returned in r0 (and r1); a larger aggregate through a
 *   hidden pointer, the first argument word
 * - a variadic function stores r0-r3 right below its stack
 *   arguments, va_list is a pointer in that array
 * - r4-r11 and r15 are callee-save
 */

typedef struct Arg Arg;
typedef struct RAlloc RAlloc;

struct Arg {
	Typ *type;
	uint w;     /* first word */
	uint n;     /* number of words */
};

struct RAlloc {
	Ins i;
	RAlloc *link;
};

enum { NAReg = 4 };

static int argreg[NAReg] = {R0, R1, R2, R3};

int csky_rsave[] = {R0, R1, R2, R3, R12, -1};
/* r8 last: it is allocatable only without a frame pointer (csky_isel) */
int csky_rclob[] = {R4, R5, R6, R7, R9, R10, R11, R8, -1};

MAKESURE(csky_arrays_ok,
	sizeof csky_rsave == (NGPS+1) * sizeof(int) &&
	sizeof csky_rclob == (NCLR+1) * sizeof(int)
);

/* layout of call's second argument (RCall)
 *
 *  29    9 8    4    0
 *  |0...00|x|xxxx|00xx|
 *          |  |     ` words returned   (0..2)
 *          |  ` registers passed       (0..4)
 *          ` r12 passes the environment
 */

bits
csky_retregs(Ref r, int p[2])
{
	bits b;
	int n;

	assert(rtype(r) == RCall);
	n = r.val & 3;
	b = 0;
	if (n >= 1)
		b |= BIT(R0);
	if (n >= 2)
		b |= BIT(R1);
	if (p) {
		p[0] = n;
		p[1] = 0;
	}
	return b;
}

bits
csky_argregs(Ref r, int p[2])
{
	bits b;
	int j, n;

	assert(rtype(r) == RCall);
	n = (r.val >> 4) & 15;
	assert(n <= NAReg);
	b = 0;
	for (j=0; j<n; j++)
		b |= BIT(argreg[j]);
	if (r.val & 0x100) {
		b |= BIT(R12);
		n++;
	}
	if (p) {
		p[0] = n;
		p[1] = 0;
	}
	return b;
}

static int
retmem(int ty)
{
	return ty >= 0 && typ[ty].size > 8;
}

/* lays out the arguments i0..i1 (op is Oarg or Opar) after
 * the first w words; returns the total number of words */
static uint
argsclass(Ins *i0, Ins *i1, Arg *a, int op, uint w)
{
	Ins *i;

	for (i=i0; i<i1; i++, a++) {
		memset(a, 0, sizeof *a);
		a->w = w;
		switch (i->op - op + Oarg) {
		case Oarg:
			a->n = i->cls == Kl ? 2 : 1;
			break;
		case Oargc:
			a->type = &typ[i->arg[0].val];
			if (a->type->size > INT_MAX - 3)
				err("aggregate argument too large");
			a->n = (a->type->size + 3) / 4;
			break;
		case Oargv:
		case Oarge:
			break;
		default:
			die("unreachable");
		}
		w += a->n;
	}
	return w;
}

static Ref
tmp(Fn *fn)
{
	return newtmp("abi", Kw, fn);
}

/* In the functions below, emit() goes backwards: the
 * instruction emitted last runs first. */

/* emits to = the high word of the long v */
static void
cphi(Ref to, Ref v, Fn *fn)
{
	Ref r;
	int64_t c;

	if (isconbits(fn, v, &c)) {
		emit(Ocopy, Kw, to, getcon(c >> 32, fn), R);
		return;
	}
	r = newtmp("abi", Kl, fn);
	emit(Ocopy, Kw, to, r, R);
	emit(Oshr, Kl, r, v, getcon(32, fn));
}

/* emits the long to = vhi:vlo */
static void
mklong(Ref to, Ref vlo, Ref vhi, Fn *fn)
{
	Ref t0, t1, t2;

	t0 = newtmp("abi", Kl, fn);
	t1 = newtmp("abi", Kl, fn);
	t2 = newtmp("abi", Kl, fn);
	emit(Oor, Kl, to, t1, t0);
	emit(Oshl, Kl, t1, t2, getcon(32, fn));
	emit(Oextuw, Kl, t2, vhi, R);
	emit(Oextuw, Kl, t0, vlo, R);
}

/* emits r = the word at off of the aggregate at p, by loads
 * that its alignment allows and that stay within its size */
static void
ldword(Ref r, Ref p, uint off, Typ *t, Fn *fn)
{
	uint64_t left;
	uint n, step, j;
	Ref v, b, s, a;

	left = t->size - off;
	n = left >= 4 ? 4 : left;
	/* Typ.align is the log2 of the alignment */
	step = t->align >= 2 ? 4 : 1u << t->align;
	while (step > n || (n % step))
		step /= 2;
	v = r;
	for (j=n; j>0; j-=step) {
		uint o;

		o = j - step;
		if (o) {
			b = tmp(fn);
			s = tmp(fn);
			a = tmp(fn);
			emit(Oor, Kw, v, a, s);
			emit(Oshl, Kw, s, b, getcon(8*o, fn));
		} else
			b = v, a = R;
		s = tmp(fn);
		emit(step == 4 ? Oload : step == 2 ? Oloaduh : Oloadub,
			Kw, b, s, R);
		emit(Oadd, Kw, s, p, getcon(off+o, fn));
		v = a;
	}
}

static void
selret(Blk *b, Fn *fn)
{
	int j, n;
	Ref r0, t[2];
	Typ *rt;

	j = b->jmp.type;
	if (!isret(j) || j == Jret0)
		return;
	r0 = b->jmp.arg;
	b->jmp.type = Jret0;
	if (j == Jretc) {
		rt = &typ[fn->retty];
		if (retmem(fn->retty)) {
			assert(rtype(fn->retr) == RTmp);
			emit(Ocopy, Kw, TMP(R0), fn->retr, R);
			emit(Oblit1, 0, R, INT(rt->size), R);
			emit(Oblit0, 0, R, r0, fn->retr);
			b->jmp.arg = CALL(1);
			return;
		}
		n = (rt->size + 3) / 4;
		if (n > 1) {
			t[1] = tmp(fn);
			emit(Ocopy, Kw, TMP(R1), t[1], R);
		}
		if (n > 0) {
			t[0] = tmp(fn);
			emit(Ocopy, Kw, TMP(R0), t[0], R);
		}
		if (n > 1)
			ldword(t[1], r0, 4, rt, fn);
		if (n > 0)
			ldword(t[0], r0, 0, rt, fn);
		b->jmp.arg = CALL(n);
	} else if (j == Jretl) {
		t[1] = tmp(fn);
		emit(Ocopy, Kw, TMP(R1), t[1], R);
		emit(Ocopy, Kw, TMP(R0), r0, R);
		cphi(t[1], r0, fn);
		b->jmp.arg = CALL(2);
	} else {
		assert(j == Jretw);
		emit(Ocopy, Kw, TMP(R0), r0, R);
		b->jmp.arg = CALL(1);
	}
}

/* Without dynamic allocations sp stays put: the outgoing
 * stack arguments then have a fixed area at the bottom of the
 * frame, in the first slots, instead of being allocated around
 * each call.  Set for the function being lowered. */
static int fixedargs;

/* whether isel gives every alloc of fn a fixed slot */
static int
allfixed(Fn *fn)
{
	Blk *b;
	Ins *i;

	for (b=fn->start; b; b=b->link)
		for (i=b->ins; i<&b->ins[b->nins]; i++) {
			if (isalloc(i->op)) {
				if (b != fn->start || i->op != Oalloc4
				|| rtype(i->arg[0]) != RCon
				|| fn->con[i->arg[0].val].bits.i >= (1 << 20))
					return 0;
			}
			/* the slots selcall and selpar add */
			if (i->op == Oargc || i->op == Oparc)
				if (typ[i->arg[0].val].align > 2)
					return 0;
			if (i->op == Ocall && !req(i->arg[1], R))
				if (typ[i->arg[1].val].align > 2)
					return 0;
		}
	return 1;
}

/* the most argument words any call of fn puts on the stack */
static uint
maxstack(Fn *fn)
{
	Blk *b;
	Ins *i, *i0;
	Arg *ac;
	uint nw, max;
	int hidden;

	max = 0;
	for (b=fn->start; b; b=b->link)
		for (i=b->ins; i<&b->ins[b->nins]; i++) {
			if (i->op != Ocall)
				continue;
			for (i0=i; i0>b->ins; i0--)
				if (!isarg((i0-1)->op))
					break;
			hidden = !req(i->arg[1], R) && retmem(i->arg[1].val);
			ac = alloc((i-i0+1) * sizeof ac[0]);
			nw = argsclass(i0, i, ac, Oarg, hidden);
			if (nw > NAReg && nw - NAReg > max)
				max = nw - NAReg;
		}
	return max;
}

static void
selcall(Fn *fn, Ins *i0, Ins *i1, RAlloc **rap)
{
	Ins *i, ains[3];
	Arg *ac, *a;
	uint nw, j, k, n, nreg, stk;
	Ref r, sp, pad, t[2], reg[NAReg], env;
	Typ *rt;
	RAlloc *ra;
	int m, hidden, nret;

	ac = alloc((i1-i0+1) * sizeof ac[0]);
	rt = 0;
	hidden = 0;
	pad = R;
	if (!req(i1->arg[1], R)) {
		assert(rtype(i1->arg[1]) == RType);
		rt = &typ[i1->arg[1].val];
		hidden = retmem(i1->arg[1].val);
	}
	env = R;
	for (i=i0; i<i1; i++)
		if (i->op == Oarge)
			env = i->arg[0];
	nw = argsclass(i0, i1, ac, Oarg, hidden);
	nreg = nw < NAReg ? nw : NAReg;
	stk = nw > NAReg ? 4 * (nw - NAReg) : 0;
	stk = (stk + 7) & -8;

	if (stk && !fixedargs)
		emit(Osalloc, Kw, R, getcon(-(int64_t)stk, fn), R);

	if (rt) {
		pad = tmp(fn);
		emit(Ocopy, Kw, i1->to, pad, R);
		/* at least word aligned: the result registers
		 * are stored as words */
		m = stkalloc(ains, pad, rt->align > 2 ? rt->align : 2,
			((rt->size ? rt->size : 1) + 3) & -4, fn);
		for (j=0; (int)j<m; j++) {
			ra = alloc(sizeof *ra);
			ra->i = ains[j];
			ra->link = *rap;
			*rap = ra;
		}
		nret = hidden ? 0 : (rt->size + 3) / 4;
		for (j=nret; j-->0;) {
			t[j] = tmp(fn);
			r = pad;
			if (j) {
				r = tmp(fn);
				emit(Ostorew, 0, R, t[j], r);
				emit(Oadd, Kw, r, pad, getcon(4*j, fn));
			} else
				emit(Ostorew, 0, R, t[j], r);
		}
		for (j=nret; j-->0;)
			emit(Ocopy, Kw, t[j], TMP(argreg[j]), R);
		/* spill and rega need a copy from a result register
		 * after each call */
		if (!nret) {
			emit(Ocopy, Kw, R, TMP(R0), R);
			nret = 1;
		}
	} else if (i1->cls == Kl) {
		t[0] = tmp(fn);
		t[1] = tmp(fn);
		mklong(i1->to, t[0], t[1], fn);
		emit(Ocopy, Kw, t[1], TMP(R1), R);
		emit(Ocopy, Kw, t[0], TMP(R0), R);
		nret = 2;
	} else {
		emit(Ocopy, i1->cls, i1->to, TMP(R0), R);
		nret = 1;
	}

	emit(Ocall, Kw, R, i1->arg[0],
		CALL((req(env, R) ? 0 : 0x100) | nreg << 4 | nret));

	/* the copies to the argument registers, all together */
	for (j=0; j<nreg; j++)
		reg[j] = tmp(fn);
	if (!req(env, R))
		emit(Ocopy, Kw, TMP(R12), env, R);
	for (j=nreg; j-->0;)
		emit(Ocopy, Kw, TMP(argreg[j]), reg[j], R);
	if (hidden)
		emit(Ocopy, Kw, reg[0], pad, R);

	/* the values of the words */
	sp = tmp(fn);
	for (i=i0, a=ac; i<i1; i++, a++) {
		if (a->n == 0)
			continue;
		if (i->op == Oargc) {
			for (j=0; j<a->n && a->w+j < NAReg; j++)
				ldword(reg[a->w+j], i->arg[1], 4*j, a->type, fn);
			if (j < a->n) {
				/* the rest of the aggregate on the stack */
				n = a->type->size - 4*j;
				k = a->w + j - NAReg;
				r = tmp(fn);
				t[0] = tmp(fn);
				emit(Oblit1, 0, R, INT(n), R);
				emit(Oblit0, 0, R, r, t[0]);
				emit(Oadd, Kw, t[0], sp, getcon(4*k, fn));
				emit(Oadd, Kw, r, i->arg[1], getcon(4*j, fn));
			}
			continue;
		}
		for (j=a->n; j-->0;) {
			t[0] = i->arg[0];
			if (a->w+j < NAReg) {
				if (j == 1)
					cphi(reg[a->w+j], t[0], fn);
				else
					emit(Ocopy, Kw, reg[a->w+j], t[0], R);
			} else {
				r = tmp(fn);
				k = a->w + j - NAReg;
				if (j == 1) {
					t[1] = tmp(fn);
					emit(Ostorew, 0, R, t[1], r);
					emit(Oadd, Kw, r, sp, getcon(4*k, fn));
					cphi(t[1], t[0], fn);
				} else {
					emit(Ostorew, 0, R, t[0], r);
					emit(Oadd, Kw, r, sp, getcon(4*k, fn));
				}
			}
		}
	}
	if (!stk)
		return;
	if (fixedargs)
		emit(Oaddr, Kw, sp, SLOT(0), R);
	else
		emit(Osalloc, Kw, sp, getcon(stk, fn), R);
}

/* returns the number of words of the named parameters */
static uint
selpar(Fn *fn, Ins *i0, Ins *i1)
{
	Arg *ac, *a;
	Ins *i, ains[3];
	uint nw, j, w, nreg;
	Ref r, v, *wv, hid, env;
	int n, hidden;

	ac = alloc((i1-i0+1) * sizeof ac[0]);
	curi = &insb[NIns];
	hidden = retmem(fn->retty);
	env = R;
	for (i=i0; i<i1; i++)
		if (i->op == Opare)
			env = i->to;
	nw = argsclass(i0, i1, ac, Opar, hidden);
	nreg = nw < NAReg ? nw : NAReg;
	fn->reg = csky_argregs(CALL((req(env, R) ? 0 : 0x100) | nreg << 4), 0);
	wv = alloc((nw+1) * sizeof wv[0]);

	/* aggregates that have words in registers are stored to
	 * a local slot; the others are used where they are */
	for (i=i0, a=ac; i<i1; i++, a++) {
		if (i->op != Oparc)
			continue;
		if (a->w >= NAReg && a->n) {
			fn->tmp[i->to.val].slot = rsval(ARGSLOT((int)(a->w - NAReg)));
			continue;
		}
		for (j=a->n; j-->0;) {
			wv[a->w+j] = tmp(fn);
			if (j) {
				r = tmp(fn);
				emit(Ostorew, 0, R, wv[a->w+j], r);
				emit(Oadd, Kw, r, i->to, getcon(4*j, fn));
			} else
				emit(Ostorew, 0, R, wv[a->w+j], i->to);
		}
		n = stkalloc(ains, i->to,
			a->type->align > 2 ? a->type->align : 2,
			a->n ? 4*a->n : 4, fn);
		for (; n>0; n--)
			emiti(ains[n-1]);
	}

	for (i=i0, a=ac; i<i1; i++, a++)
		if (i->op != Oparc) {
			for (j=0; j<a->n; j++)
				wv[a->w+j] = a->n == 2 ? tmp(fn) : i->to;
			if (a->n == 2)
				mklong(i->to, wv[a->w], wv[a->w+1], fn);
		}

	hid = R;
	if (hidden) {
		hid = tmp(fn);
		fn->retr = hid;
		wv[0] = hid;
	}

	/* the words from the stack */
	for (i=i0, a=ac; i<i1; i++, a++) {
		if (i->op == Oparc && a->w >= NAReg)
			continue;
		for (j=0; j<a->n; j++) {
			w = a->w + j;
			if (w >= NAReg)
				emit(Oload, Kw, wv[w], ARGSLOT((int)(w - NAReg)), R);
		}
	}

	/* the words from the registers, first */
	if (!req(env, R))
		emit(Ocopy, Kw, env, TMP(R12), R);
	for (j=nreg; j-->0;) {
		v = wv[j];
		emit(Ocopy, Kw, v, TMP(argreg[j]), R);
	}
	return nw;
}

static void
selvastart(Fn *fn, uint nw, Ref ap)
{
	Ref r;

	/* va_list is a pointer to the next argument */
	r = tmp(fn);
	emit(Ostorew, Kw, R, r, ap);
	emit(Oaddr, Kw, r, ARGSLOT((int)nw - NAReg), R);
}

static void
selvaarg(Fn *fn, Ins *i)
{
	Ref r0, r1;

	assert(i->cls == Kw || i->cls == Kl);
	r0 = tmp(fn);
	r1 = tmp(fn);
	emit(Ostorew, Kw, R, r1, i->arg[0]);
	emit(Oadd, Kw, r1, r0, getcon(i->cls == Kl ? 8 : 4, fn));
	emit(Oload, i->cls, i->to, r0, R);
	emit(Oload, Kw, r0, i->arg[0], R);
}

/* CK803 has no thread pointer and csky-elf-gcc no TLS model:
 * a thread-local object is __emutls_v.NAME, and its address comes
 * from libgcc's __emutls_get_address (emit.c's emitdat writes the
 * object). */

static Ins *tb; /* the new instructions of a block */
static uint ntb;

static void
tadd(int op, int cls, Ref to, Ref a0, Ref a1)
{
	vgrow(&tb, ++ntb);
	tb[ntb-1] = (Ins){.op = op, .cls = cls, .to = to, .arg = {a0, a1}};
}

static int
isthread(Ref r, Fn *fn)
{
	return rtype(r) == RCon && fn->con[r.val].type == CAddr
		&& (fn->con[r.val].sym.type & SThr);
}

/* appends the computation of the address r */
static Ref
tlsval(Ref r, Fn *fn)
{
	Con c, v;
	char *n;
	Ref t, t1;

	c = fn->con[r.val];
	n = str(c.sym.id);
	memset(&v, 0, sizeof v);
	v.type = CAddr;
	v.sym.id = intern(n[0] == '"'
		? strf(PFn, "\"__emutls_v.%s", n+1)
		: strf(PFn, "__emutls_v.%s", n));
	t = newtmp("tls", Kw, fn);
	tadd(Oarg, Kw, R, newcon(&v, fn), R);
	v.sym.id = intern("__emutls_get_address");
	tadd(Ocall, Kw, t, newcon(&v, fn), R);
	fn->leaf = 0;
	if (!c.bits.i)
		return t;
	t1 = newtmp("tls", Kw, fn);
	tadd(Oadd, Kw, t1, t, getcon(c.bits.i, fn));
	return t1;
}

static void
tlsaddr(Fn *fn)
{
	Blk *b;
	Phi *p;
	Ins *i, *i1, *j, ins;
	uint a, k;
	int n, any;

	any = 0;
	for (k=0; k<(uint)fn->ncon; k++)
		if (fn->con[k].type == CAddr && (fn->con[k].sym.type & SThr))
			any = 1;
	if (!any)
		return;
	tb = vnew(0, sizeof tb[0], PFn);
	/* phi arguments are computed at the end of the predecessor */
	for (b=fn->start; b; b=b->link)
		for (p=b->phi; p; p=p->link)
			for (a=0; a<p->narg; a++)
				if (isthread(p->arg[a], fn)) {
					Blk *pb = p->blk[a];

					ntb = 0;
					for (i=pb->ins; i<&pb->ins[pb->nins]; i++)
						tadd(i->op, i->cls, i->to,
							i->arg[0], i->arg[1]);
					p->arg[a] = tlsval(p->arg[a], fn);
					idup(pb, tb, ntb);
				}
	for (b=fn->start; b; b=b->link) {
		ntb = 0;
		for (i=b->ins; i<&b->ins[b->nins]; i=i1) {
			/* the arguments of a call stay together */
			for (i1=i; i1<&b->ins[b->nins]-1 && isarg(i1->op); i1++)
				;
			i1++;
			for (j=i; j<i1; j++)
				for (n=0; n<2; n++)
					if (isthread(j->arg[n], fn))
						j->arg[n] = tlsval(j->arg[n], fn);
			for (j=i; j<i1; j++) {
				ins = *j;
				tadd(ins.op, ins.cls, ins.to,
					ins.arg[0], ins.arg[1]);
			}
		}
		if (isthread(b->jmp.arg, fn))
			b->jmp.arg = tlsval(b->jmp.arg, fn);
		idup(b, tb, ntb);
	}
}

/* what the target cannot compile is an error */
static void
refuse(Fn *fn)
{
	static char *msg = "the csky target does not support %s (function %s)";
	Blk *b;
	Ins *i;
	Con *c;

	for (b=fn->start; b; b=b->link)
		for (i=b->ins; i<&b->ins[b->nins]; i++)
			/* the vectorizer's own operations */
			if (i->op != Ovaarg && i->op != Ovastart
			&& optab[i->op].name[0] == 'v')
				err(msg, optab[i->op].name, fn->name);
	/* static linking: direct references */
	for (c=fn->con; c<&fn->con[fn->ncon]; c++)
		if (c->type == CAddr)
			c->sym.type &= ~SExt;
}

/* soft float and libgcc */

static int
wcls(int k)
{
	return k == Ks ? Kw : k == Kd ? Kl : k;
}

static Ref
libsym(char *name, Fn *fn)
{
	Con c;

	memset(&c, 0, sizeof c);
	c.type = CAddr;
	c.sym.id = intern(name);
	return newcon(&c, fn);
}

/* emits to =k call name(a, b); b may be R */
static void
libcall(char *name, int k, Ref to, int ka, Ref a, int kb, Ref b, Fn *fn)
{
	emit(Ocall, k, to, libsym(name, fn), R);
	if (!req(b, R))
		emit(Oarg, kb, R, b, R);
	emit(Oarg, ka, R, a, R);
	fn->leaf = 0;
}

/* the single precision operations of a CK803 FPU; returns 0
 * for the others, which stay calls */
static int
fpuins(Ins *i, Fn *fn)
{
	static int arith[] = {Oxfadd, Oxfsub, Oxfmul, Oxfdiv};
	/* a > b is b < a, a <= b is b >= a */
	static struct { int op, swap; } cmps[] = {
		[Cfeq] = {Oxfceq, 0},
		[Cfne] = {Oxfcne, 0},
		[Cflt] = {Oxfclt, 0},
		[Cfgt] = {Oxfclt, 1},
		[Cfge] = {Oxfcge, 0},
		[Cfle] = {Oxfcge, 1},
		[Cfo] = {Oxfco, 0},
		[Cfuo] = {Oxfcuo, 0},
	};
	int c, ka;

	switch (i->op) {
	case Oadd: case Osub: case Omul: case Odiv:
		if (i->cls != Ks)
			return 0;
		c = i->op == Oadd ? 0 : i->op == Osub ? 1
			: i->op == Omul ? 2 : 3;
		emit(arith[c], Kw, i->to, i->arg[0], i->arg[1]);
		return 1;
	case Ostosi:
	case Ostoui:
		if (i->cls != Kw)
			return 0;
		emit(i->op == Ostosi ? Oxfstosi : Oxfstoui, Kw, i->to,
			i->arg[0], R);
		return 1;
	case Oswtof:
	case Ouwtof:
		if (i->cls != Ks)
			return 0;
		emit(i->op == Oswtof ? Oxfsitos : Oxfuitos, Kw, i->to,
			i->arg[0], R);
		return 1;
	default:
		break;
	}
	if (iscmp(i->op, &ka, &c) && ka == Ks && c >= NCmpI) {
		c -= NCmpI;
		emit(cmps[c].op, i->cls, i->to, i->arg[cmps[c].swap],
			i->arg[!cmps[c].swap]);
		return 1;
	}
	return 0;
}

/* lowers the instruction if it needs libgcc or is about
 * floats; returns 0 when it is to be kept (with its class
 * changed to the integer one) */
static int
softins(Ins *i, Fn *fn)
{
	static struct { char *s, *d; } arith[] = {
		[0] = {"__addsf3", "__adddf3"},
		[1] = {"__subsf3", "__subdf3"},
		[2] = {"__mulsf3", "__muldf3"},
		[3] = {"__divsf3", "__divdf3"},
	};
	static struct { char *s, *d; int c; } cmps[] = {
		[Cfeq] = {"__eqsf2", "__eqdf2", Cieq},
		[Cfge] = {"__gesf2", "__gedf2", Cisge},
		[Cfgt] = {"__gtsf2", "__gtdf2", Cisgt},
		[Cfle] = {"__lesf2", "__ledf2", Cisle},
		[Cflt] = {"__ltsf2", "__ltdf2", Cislt},
		[Cfne] = {"__nesf2", "__nedf2", Cine},
		[Cfo]  = {"__unordsf2", "__unorddf2", Cieq},
		[Cfuo] = {"__unordsf2", "__unorddf2", Cine},
	};
	char *n;
	int k, c, d, ka;
	int64_t v;
	Ref r;

	k = i->cls;
	d = k == Kd;
	if (T.hardfp && fpuins(i, fn))
		return 1;
	switch (i->op) {
	/* CK803 has no atomic instructions: the calls gcc makes,
	 * which the program's libatomic provides (on this one core,
	 * by masking interrupts) */
	case Oxadd:
		r = newtmp("abi", Kw, fn);
		emit(Ocall, k, i->to, libsym(k == Kl ? "__atomic_fetch_add_8"
			: "__atomic_fetch_add_4", fn), R);
		emit(Oarg, Kw, R, r, R);
		emit(Oarg, k, R, i->arg[1], R);
		emit(Oarg, Kw, R, i->arg[0], R);
		emit(Ocopy, Kw, r, getcon(5, fn), R); /* seq_cst */
		fn->leaf = 0;
		return 1;
	case Oadd: case Osub: case Omul: case Odiv:
		if (KBASE(k) == 1) {
			c = i->op == Oadd ? 0 : i->op == Osub ? 1
				: i->op == Omul ? 2 : 3;
			libcall(d ? arith[c].d : arith[c].s, wcls(k), i->to,
				wcls(k), i->arg[0], wcls(k), i->arg[1], fn);
			return 1;
		}
		if (k == Kl && i->op == Omul) {
			libcall("__muldi3", Kl, i->to,
				Kl, i->arg[0], Kl, i->arg[1], fn);
			return 1;
		}
		if (k != Kl || i->op != Odiv)
			return 0;
		n = "__divdi3";
		goto longdiv;
	case Orem:
		n = "__moddi3";
		goto longdiv;
	case Oudiv:
		n = "__udivdi3";
		goto longdiv;
	case Ourem:
		n = "__umoddi3";
	longdiv:
		if (k != Kl)
			return 0;
		if ((i->op == Oudiv || i->op == Ourem)
		&& isconbits(fn, i->arg[1], &v) && v > 0 && (v & (v-1)) == 0) {
			for (c=0; ((uint64_t)1 << c) != (uint64_t)v; c++)
				;
			if (i->op == Oudiv)
				emit(Oshr, Kl, i->to, i->arg[0], getcon(c, fn));
			else
				emit(Oand, Kl, i->to, i->arg[0], getcon(v-1, fn));
			return 1;
		}
		libcall(n, Kl, i->to, Kl, i->arg[0], Kl, i->arg[1], fn);
		return 1;
	case Oneg:
		if (KBASE(k) != 1)
			return 0;
		emit(Oxor, wcls(k), i->to, i->arg[0],
			getcon(d ? INT64_MIN : (int64_t)0x80000000, fn));
		return 1;
	case Oexts:
		libcall("__extendsfdf2", Kl, i->to, Kw, i->arg[0], 0, R, fn);
		return 1;
	case Otruncd:
		libcall("__truncdfsf2", Kw, i->to, Kl, i->arg[0], 0, R, fn);
		return 1;
	case Ostosi:
		libcall(k == Kl ? "__fixsfdi" : "__fixsfsi", k, i->to,
			Kw, i->arg[0], 0, R, fn);
		return 1;
	case Ostoui:
		libcall(k == Kl ? "__fixunssfdi" : "__fixunssfsi", k, i->to,
			Kw, i->arg[0], 0, R, fn);
		return 1;
	case Odtosi:
		libcall(k == Kl ? "__fixdfdi" : "__fixdfsi", k, i->to,
			Kl, i->arg[0], 0, R, fn);
		return 1;
	case Odtoui:
		libcall(k == Kl ? "__fixunsdfdi" : "__fixunsdfsi", k, i->to,
			Kl, i->arg[0], 0, R, fn);
		return 1;
	case Oswtof:
		n = d ? "__floatsidf" : "__floatsisf";
		ka = Kw;
		goto tof;
	case Ouwtof:
		n = d ? "__floatunsidf" : "__floatunsisf";
		ka = Kw;
		goto tof;
	case Osltof:
		n = d ? "__floatdidf" : "__floatdisf";
		ka = Kl;
		goto tof;
	case Oultof:
		n = d ? "__floatundidf" : "__floatundisf";
		ka = Kl;
	tof:
		libcall(n, wcls(k), i->to, ka, i->arg[0], 0, R, fn);
		return 1;
	case Ocast:
		emit(Ocopy, wcls(k), i->to, i->arg[0], R);
		return 1;
	default:
		break;
	}
	if (iscmp(i->op, &ka, &c) && c >= NCmpI) {
		c -= NCmpI;
		d = ka == Kd;
		r = newtmp("abi", Kw, fn);
		emit(Ocmpw + cmps[c].c, k, i->to, r, CON_Z);
		libcall(d ? cmps[c].d : cmps[c].s, Kw, r,
			wcls(ka), i->arg[0], wcls(ka), i->arg[1], fn);
		return 1;
	}
	return 0;
}

/* abi0: the refusals; floats and the long multiplications
 * and divisions become libgcc calls; then the sub-word
 * arguments and returns, extended by the caller and the
 * callee */
void
csky_abi0(Fn *fn)
{
	Blk *b;
	Phi *p;
	Ins *i0, *i1, *i, ins;
	int j, op, t;
	Ref r;

	refuse(fn);
	tlsaddr(fn);
	for (b=fn->start; b; b=b->link) {
		for (p=b->phi; p; p=p->link)
			p->cls = wcls(p->cls);
		curi = &insb[NIns];
		j = b->jmp.type;
		if (isretbh(j)) {
			r = tmp(fn);
			op = Oextsb + (j - Jretsb);
			emit(op, Kw, r, b->jmp.arg, R);
			b->jmp.arg = r;
			b->jmp.type = Jretw;
		}
		if (b->jmp.type == Jrets)
			b->jmp.type = Jretw;
		if (b->jmp.type == Jretd)
			b->jmp.type = Jretl;
		for (i=&b->ins[b->nins]; i>b->ins;) {
			--i;
			ins = *i;
			/* cmpxchg0 (address, expected) and cmpxchg1
			 * (that pair, desired): one call */
			if (i->op == Ocmpxchg1) {
				assert((i-1)->op == Ocmpxchg0);
				emit(Ocall, i->cls, i->to, libsym(i->cls == Kl
					? "__sync_val_compare_and_swap_8"
					: "__sync_val_compare_and_swap_4", fn), R);
				emit(Oarg, i->cls, R, i->arg[1], R);
				emit(Oarg, i->cls, R, (i-1)->arg[1], R);
				emit(Oarg, Kw, R, (i-1)->arg[0], R);
				fn->leaf = 0;
				--i;
				continue;
			}
			if (softins(&ins, fn))
				continue;
			if (ins.op == Ostores)
				ins.op = Ostorew;
			if (ins.op == Ostored)
				ins.op = Ostorel;
			if (ins.op != Ocall || req(ins.arg[1], R))
				ins.cls = wcls(ins.cls);
			emiti(ins);
			if (isparbh(i->op))
				curi->op = Opar;
			if (isarg(i->op))
				curi->cls = wcls(i->cls);
			if (i->op != Ocall)
				continue;
			for (i0=i1=i; i0>b->ins; i0--)
				if (!isarg((i0-1)->op))
					break;
			for (i=i1; i>i0;) {
				emiti(*--i);
				curi->cls = wcls(i->cls);
				if (isargbh(i->op)) {
					i->to = tmp(fn);
					curi->op = Oarg;
					curi->arg[0] = i->to;
				}
			}
			for (i=i1; i>i0;)
				if (isargbh((--i)->op)) {
					op = Oextsb + (i->op - Oargsb);
					emit(op, Kw, i->to, i->arg[0], R);
				}
		}
		idup(b, curi, &insb[NIns]-curi);
	}
	for (t=Tmp0; t<fn->ntmp; t++)
		fn->tmp[t].cls = wcls(fn->tmp[t].cls);
}

void
csky_abi(Fn *fn)
{
	Blk *b;
	Ins *i, *i0;
	RAlloc *ral;
	int n0, n1, ioff;
	uint nw;

	for (b=fn->start; b; b=b->link)
		b->visit = 0;

	fixedargs = allfixed(fn);
	if (fixedargs)
		fn->slot = maxstack(fn);

	/* lower parameters */
	for (b=fn->start, i=b->ins; i<&b->ins[b->nins]; i++)
		if (!ispar(i->op))
			break;
	nw = selpar(fn, b->ins, i);
	n0 = &insb[NIns] - curi;
	ioff = i - b->ins;
	n1 = b->nins - ioff;
	vgrow(&b->ins, n0+n1);
	icpy(b->ins+n0, b->ins+ioff, n1);
	icpy(b->ins, curi, n0);
	b->nins = n0+n1;

	/* lower calls, returns, and vararg instructions */
	ral = 0;
	b = fn->start;
	do {
		if (!(b = b->link))
			b = fn->start; /* do it last */
		if (b->visit)
			continue;
		curi = &insb[NIns];
		selret(b, fn);
		for (i=&b->ins[b->nins]; i!=b->ins;)
			switch ((--i)->op) {
			default:
				emiti(*i);
				break;
			case Ocall:
				for (i0=i; i0>b->ins; i0--)
					if (!isarg((i0-1)->op))
						break;
				selcall(fn, i0, i, &ral);
				i = i0;
				break;
			case Oehptr:
			case Oehsel:
				/* the personality installs them in r0, r1 */
				if (!b->ehpad)
					err("%s is only for a landing pad",
						optab[i->op].name);
				emit(Ocopy, Kw, i->to,
					TMP(i->op == Oehptr ? R0 : R1), R);
				break;
			case Ovastart:
				selvastart(fn, nw, i->arg[0]);
				break;
			case Ovaarg:
				selvaarg(fn, i);
				break;
			case Oarg:
			case Oargc:
				die("unreachable");
			}
		if (b == fn->start)
			for (; ral; ral=ral->link)
				emiti(ral->i);
		idup(b, curi, &insb[NIns]-curi);
	} while (b != fn->start);

	if (debug['A']) {
		fprintf(stderr, "\n> After ABI lowering:\n");
		printfn(fn, stderr);
	}
}
