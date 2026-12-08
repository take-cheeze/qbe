/* Loop vectorizer (nfcxx, -V; amd64_sysv with SSE2).
 *
 * It runs after the SSA passes and before instruction selection, and changes a loop
 * whose body is element-wise over arrays into a vector loop in front of the scalar one:
 *
 *	P:   ...                              the entry of H from outside the loop
 *	     jmp H                            (P -> Chk -> Hv when the loop stores to an array)
 *	Chk: ov = overlap of the stored arrays with the others; jnz ov, H, Hv
 *	Hv:  iv = phi(P: i0, Bv: ivn)         the vector header: runs while i + VF <= n
 *	     va = phi(P: vid, Bv: van)        one vector accumulator per reduction
 *	     tt = add iv, VF
 *	     cc = cslew tt, n
 *	     jnz cc, Bv, H or Rd
 *	Bv:  the body on lanes iv .. iv+VF-1
 *	     ivn = add iv, VF
 *	     jmp Hv
 *	Rd:  the lanes of each accumulator are folded into the scalar one, the value of
 *	     the scalar loop's entry (only with reductions)
 *	     jmp H
 *	H:   i = phi(.. ..), acc = phi(.. Rd: the folded value ..)   the scalar loop, unchanged
 *	     c = csltw i, n
 *	     jnz c, B, E
 *	B:   ... the scalar body ...
 *	L:   i2 = add i, 1
 *	     jmp H
 *
 * Recognized loops (anything else is left alone):
 *   - H: the induction phi i (class w), one instruction c = csltw i, n with n a
 *     temporary of class w defined outside the loop, or a constant; jnz c, B, E.
 *   - Other phis of H are integer reductions (at most NRED): acc = phi(P: init, L: acc2)
 *     with acc2 = op acc, lane, op one of add, and, or, xor, lane a w lane of the loop.
 *   - H has two predecessors: P outside the loop, and the latch L.
 *   - B up to L is a chain of blocks, each with one predecessor, no phi, and a jmp; L jumps to H.
 *   - Body instructions are one of:
 *       index arithmetic on i: extsw, extuw, mul or shl by a constant (class l);
 *       an address add base, off with base a loop-invariant temporary (class l) and off an
 *       index whose step per i equals the element size of the access;
 *       a load of a w, s or d element at such an address, giving a vector lane;
 *       w add, sub, and, or, xor, or s or d add, sub, mul, div on vector lanes, invariant
 *       scalars (broadcast) and constants, with at least one lane operand;
 *       a store of a lane of the same width at such an address;
 *       the latch i2 = add i, 1, and the reductions' latch values.
 *   - No other instruction, phi, call, or memory access. A value defined in the body is
 *     used only in the body (the latch aside: H's phi uses it).
 *   - All lanes of a loop have one width: 2 for doubles, else 4; w/s with d is refused.
 *     Reductions need the 4 w lanes.
 *   - An array (base) accessed with two different element sizes is refused.
 *   - When the loop stores and touches more than one base, Chk tests at run time that the
 *     index range [base, base + n*size) of each stored base does not overlap any other base's
 *     range; if one does, the scalar loop runs. Ranges start at the base: a superset of the
 *     accessed elements, so the test is conservative.
 *
 * The vector loop runs while iv + VF <= n: each lane i < n of the scalar loop. A bound near
 * INT_MAX can overflow iv + VF; the scalar loop has the same limit at i + 1.
 */

#include "all.h"

static int wideok(void);

/* lane kinds of a vector value */
enum {
	LNone,
	LW,	/* 4 x int32 */
	LS,	/* 4 x float */
	LD,	/* 2 x double */
	LM,	/* a mask: the lanes of a comparison (w) */
};

enum {
	NBREF = 16,	/* the distinct bases of a loop */
	NRED = 4,	/* the reductions of a loop */
	NACC = 32,	/* the element accesses of a loop */
	NBODY = 32,	/* the blocks of a loop body */
};

typedef struct Loop Loop;
struct Loop {
	Blk *H, *P, *L;
	Blk *body[NBODY];
	int guard[NBODY];	/* per body block: 0 always, 1 on the true path, 2 on the false path */
	Blk *cb, *tb, *fb, *join;	/* the condition's block, its true and false blocks (fb 0 for a triangle), the join */
	int hascond;
	int lastsel;	/* a sel0 was seen: the sel1 after it selects by its mask */
	int nmask;	/* the masks of the body (compares used by a select or the branch) */
	Ref selm;	/* build: the mask of the last sel0 */
	Ref cond;	/* the condition: a temporary of cb's jnz */
	Ref cmask;	/* build: the mask of the condition */
	Ref vones;	/* build: all ones, for the complements of masks */
	uint nbody;
	Phi *ph;	/* the induction phi */
	int ia;		/* index in ph of the value from P; 1 - ia is the latch's */
	Ref i;		/* the induction temporary (ph->to) */
	Ref lat;	/* the latch value i2 */
	Ref n;		/* the bound */
	int ivcls;	/* the class of i and the bound: Kw or Kl */
	int cmpop;	/* the exit test: 0 lt, 1 le, 2 gt, 3 ge (signed) */
	int64_t ivstep;	/* +1 for lt and le, -1 for gt and ge */
	int ptr;	/* a pointer induction: the accesses are through i itself, stepping by unit bytes */
	int64_t unit;	/* the bytes per iteration of i (1 for an index) */
	int vf;		/* lanes per vector */
	int wide;	/* -Y: 256-bit vectors, 8 lanes of int32 or float32 (AVX2), or 4 lanes of double (dbl) */
	int dbl;
	int rvv;	/* -Y on rv64: four lanes of int32 or float32 in v registers (RVV) */
	int nst;	/* stores */
	uint nt;	/* fn->ntmp when the loop was found */
	char *inl;	/* per temporary: defined in the loop */
	char *dch;	/* per temporary: defined in the body (not the latch) */
	char *idx;	/* per temporary: an index derived from i */
	char *adr;	/* per temporary: an address (base + index) */
	char *strd;	/* per address: a stride-2 access (two vectors, shuffled) */
	int anystrd;
	int idata;	/* the induction i is used as a value (lane); its vector: vi */
	Ref vi, vin, vstep, viota;
	Ref strz, strodd;	/* build: zero, and the odd lanes' mask, for the stride-2 stores */
	char *lane;	/* per temporary: a vector value, its lane kind */
	int64_t *step;	/* per index or address: its step in bytes per i */
	int64_t *ioff;	/* per index or address: its constant byte offset */
	Ref *base;	/* per address: its base */
	char *inb;	/* per block id: in the loop (header or body) */
	Ref *map;	/* build: per temporary, its vector value or clone */
	int nbref;	/* the distinct bases of the accesses */
	int nacc;
	int conv;	/* the int-double conversions of the body */
	int64_t acc_off[NACC];	/* per access: its byte offset from its base at i = 0 */
	int acc_base[NACC];
	int acc_st[NACC];	/* stored to */
	Ref bref[NBREF];
	int bsz[NBREF];	/* per base: the element size */
	int bst[NBREF];	/* per base: stored to */
	/* reductions: the phis of H besides i */
	int nred;
	Phi *redph[NRED];
	Ref redinit[NRED];	/* the entry from P */
	Ref redlat[NRED];	/* the latch value */
	int redop[NRED];	/* Oadd, Oand, Oor or Oxor */
	int redseen[NRED];	/* the latch value was found in the body */
	int *redof;		/* per temporary: k+1 for the accumulator of reduction k, -(k+1) for its latch */
	Ref redvi[NRED];	/* build: the identity vector, the entry of the vector accumulator */
	Ref redva[NRED];	/* build: the vector accumulator (Hv's phi) */
	Ref redvn[NRED];	/* build: its next value (Bv) */
	Ref redhs[NRED];	/* build: the scalar accumulator (Hv's phi), the entry's init */
	Ref redrd[NRED];	/* build: the folded scalar value (Rd) */
	int redcls[NRED];	/* the class of the accumulator: Kw, or Ks and Kd with -F */
};

static int lanecmp(int op);
static int flanecmp(int op);
static int fcmpcls(int op);
static int issel0(Fn *fn, int tn);

struct Stats {
	int nld, nst;
	int hasd, hasws;
	int nvec;
	int conv;
};

/* a loop the pass refuses: under -d V, the line of the refusal */
static Fn *vecfn;	/* the function being looked at, for the remarks */

static int
rej(int line)
{
	if (debug['V'] || vecremarks)
		fprintf(stderr, "vec: %s: refused at vec.c:%d\n", vecfn ? vecfn->name : "?", line);
	return 0;
}

static int
conint(Fn *fn, Ref r, int64_t *v)
{
	if (rtype(r) != RCon || fn->con[r.val].type != CBits)
		return 0;
	*v = fn->con[r.val].bits.i;
	return 1;
}

static int
isidx(Loop *lp, Ref r)
{
	return rtype(r) == RTmp && lp->idx[r.val];
}

static int
isadr(Loop *lp, Ref r)
{
	return rtype(r) == RTmp && (lp->adr[r.val] || (lp->ptr && lp->idx[r.val]));
}

/* a loop-invariant temporary of class k */
static int
isinv(Fn *fn, Loop *lp, Ref r, int k)
{
	return rtype(r) == RTmp && !lp->inl[r.val] && fn->tmp[r.val].cls == k;
}

static int
vecop(int op, int kind)
{
	switch (kind) {
	case LW:
		switch (op) {
		case Omul: return -2;	/* no SSE2 instruction: mulw() */
		case Oadd: return Ovecaddw;
		case Osub: return Ovecsubw;
		case Oand: return Ovecandw;
		case Oor:  return Ovecorw;
		case Oxor: return Ovecxorw;
		}
		break;
	case LS:
		switch (op) {
		case Oadd: return Ovecadds;
		case Osub: return Ovecsubs;
		case Omul: return Ovecmuls;
		case Odiv: return Ovecdivs;
		}
		break;
	case LD:
		switch (op) {
		case Oadd: return Ovecaddd;
		case Osub: return Ovecsubd;
		case Omul: return Ovecmuld;
		case Odiv: return Ovecdivd;
		}
		break;
	}
	return -1;
}

/* an element access at address a: the address steps by the element size, and the base has one size */
static int
access(Loop *lp, Ref a, int size, int kind, int store, struct Stats *st)
{
	Ref b;
	int j;

	if (!isadr(lp, a))
		return 0;
	if (lp->ptr ? (lp->step[a.val] != size && lp->step[a.val] != -size)
	            : (lp->step[a.val] != size && lp->step[a.val] != 2*size))
		return 0;
	/* a stride-2 access covers the element and its neighbour: its base is then of size 2*size */
	if (!lp->ptr && lp->step[a.val] == 2*size) {
		lp->strd[a.val] = 1;
		lp->anystrd = 1;
		size = 2*size;
	}
	b = lp->base[a.val];
	for (j=0; j<lp->nbref; j++)
		if (req(lp->bref[j], b))
			break;
	if (j == lp->nbref) {
		if (lp->nbref == NBREF)
			return 0;
		lp->bref[j] = b;
		lp->bsz[j] = size;
		lp->bst[j] = 0;
		lp->nbref++;
	} else if (lp->bsz[j] != size)
		return 0;
	if (store)
		lp->bst[j] = 1;
	if (lp->nacc == NACC)
		return 0;
	lp->acc_off[lp->nacc] = lp->ioff[a.val];
	lp->acc_base[lp->nacc] = j;
	lp->acc_st[lp->nacc] = store;
	lp->nacc++;
	if (kind == LD)
		st->hasd = 1;
	else
		st->hasws = 1;
	st->nvec++;
	return 1;
}

/* check one body instruction, and record what it defines */
static int
classify(Fn *fn, Loop *lp, Ins *ins, struct Stats *st)
{
	int64_t c;
	int kind, size, k, j, nlane;
	Ref a0, a1, to, a[2];
	int tn;

	to = ins->to;
	tn = rtype(to) == RTmp ? to.val : -1;
	a0 = ins->arg[0];
	a1 = ins->arg[1];

	/* index arithmetic on i */
	if ((ins->op == Oextsw || ins->op == Oextuw) && ins->cls == Kl && isidx(lp, a0)) {
		if (tn < 0) return 0;
		lp->idx[tn] = 1;
		lp->step[tn] = lp->step[a0.val];
		lp->ioff[tn] = lp->ioff[a0.val];
		lp->dch[tn] = 1;
		return 1;
	}
	if (ins->op == Omul && ins->cls == Kl) {
		if (isidx(lp, a0) && conint(fn, a1, &c))
			;
		else if (isidx(lp, a1) && conint(fn, a0, &c))
			a0 = a1;
		else
			return 0;
		if (tn < 0 || c > (1 << 20) || c < -(1 << 20))
			return 0;
		lp->idx[tn] = 1;
		lp->step[tn] = lp->step[a0.val] * c;
		lp->ioff[tn] = lp->ioff[a0.val] * c;
		lp->dch[tn] = 1;
		return 1;
	}
	if (ins->op == Oshl && ins->cls == Kl && isidx(lp, a0) && conint(fn, a1, &c)) {
		if (tn < 0 || c < 0 || c > 3)
			return 0;
		lp->idx[tn] = 1;
		lp->step[tn] = lp->step[a0.val] << c;
		lp->ioff[tn] = lp->ioff[a0.val] << c;
		lp->dch[tn] = 1;
		return 1;
	}
	/* an index plus a constant: the same index, shifted by that many bytes */
	if (ins->op == Oadd && ins->cls == Kl && tn >= 0) {
		Ref ix = a0;
		if ((isidx(lp, a0) && conint(fn, a1, &c)) || (isidx(lp, a1) && conint(fn, a0, &c))) {
			if (!isidx(lp, a0))
				ix = a1;
			if (c > (1LL << 31) || c < -(1LL << 31))
				return 0;
			lp->idx[tn] = 1;
			lp->step[tn] = lp->step[ix.val];
			lp->ioff[tn] = lp->ioff[ix.val] + c;
			lp->dch[tn] = 1;
			return 1;
		}
	}
	/* an address: an index plus a loop-invariant base */
	if (ins->op == Oadd && ins->cls == Kl) {
		if (tn < 0)
			return 0;
		if (isidx(lp, a0) && isinv(fn, lp, a1, Kl)) {
			lp->step[tn] = lp->step[a0.val];
			lp->ioff[tn] = lp->ioff[a0.val];
			lp->base[tn] = a1;
		} else if (isidx(lp, a1) && isinv(fn, lp, a0, Kl)) {
			lp->step[tn] = lp->step[a1.val];
			lp->ioff[tn] = lp->ioff[a1.val];
			lp->base[tn] = a0;
		} else
			return 0;
		lp->adr[tn] = 1;
		lp->dch[tn] = 1;
		return 1;
	}
	/* element stores: the value is a lane of the same width */
	if (ins->op == Ostorew || ins->op == Ostores || ins->op == Ostored) {
		kind = ins->op == Ostorew ? LW : ins->op == Ostores ? LS : LD;
		size = kind == LD ? 8 : 4;
		if (rtype(a0) != RTmp || lp->lane[a0.val] != kind)
			return 0;
		if (req(a0, lp->i))
			lp->idata = 1;
		if (!access(lp, a1, size, kind, 1, st))
			return 0;
		st->nst++;
		return 1;
	}
	/* the conversions of mixed lanes: w to d (cvtdq2pd) and d to w (cvttpd2dq); the lanes are two wide then */
	if ((ins->op == Oswtof && ins->cls == Kd && rtype(a0) == RTmp && lp->lane[a0.val] == LW) ||
	    (ins->op == Odtosi && ins->cls == Kw && rtype(a0) == RTmp && lp->lane[a0.val] == LD)) {
		if (tn < 0)
			return 0;
		lp->lane[tn] = ins->op == Oswtof ? LD : LW;
		lp->dch[tn] = 1;
		st->nvec++;
		st->conv++;
		if (lp->lane[tn] == LD)
			st->hasd = 1;
		else
			st->hasws = 1;
		return 1;
	}
	/* element loads */
	if (ins->op == Oloadsw && ins->cls == Kw) {
		kind = LW; size = 4;
	} else if (ins->op == Oload && ins->cls == Ks) {
		kind = LS; size = 4;
	} else if (ins->op == Oload && ins->cls == Kd) {
		kind = LD; size = 8;
	} else
		kind = LNone;
	if (kind != LNone) {
		if (tn < 0 || !access(lp, a0, size, kind, 0, st))
			return 0;
		st->nld++;
		lp->lane[tn] = kind;
		lp->dch[tn] = 1;
		return 1;
	}
	/* the latch value of a reduction: acc2 = op acc, lane */
	if (tn >= 0 && lp->redof[tn] < 0) {
		k = -lp->redof[tn] - 1;
		kind = lp->redcls[k] == Kw ? LW : lp->redcls[k] == Ks ? LS : LD;
		if (ins->cls != lp->redcls[k])
			return 0;
		if (kind == LW ? (ins->op != Oadd && ins->op != Oand && ins->op != Oor && ins->op != Oxor)
		               : ins->op != Oadd)
			return 0;
		if (req(a0, lp->redph[k]->to) && rtype(a1) == RTmp && lp->lane[a1.val] == kind)
			;
		else if (req(a1, lp->redph[k]->to) && rtype(a0) == RTmp && lp->lane[a0.val] == kind)
			;
		else
			return 0;
		if (req(a0, lp->i) || req(a1, lp->i))
			lp->idata = 1;
		lp->redop[k] = ins->op;
		lp->redseen[k] = 1;
		st->nvec++;
		if (kind == LD)
			st->hasd = 1;
		else
			st->hasws = 1;
		return 1;
	}
	/* the select form of an if (ifopt's sel0 and sel1): sel0 names the mask, sel1 selects two lanes by it */
	if (ins->op == Osel0) {
		if (rtype(a0) != RTmp || lp->lane[a0.val] != LM)
			return 0;
		lp->lastsel = 1;
		return 1;
	}
	if (ins->op == Osel1) {
		if (ins->cls != Kw || tn < 0 || !lp->lastsel)
			return 0;
		for (j=0; j<2; j++) {
			if (rtype(ins->arg[j]) != RTmp || lp->lane[ins->arg[j].val] != LW)
				return 0;
		}
		lp->lane[tn] = LW;
		lp->dch[tn] = 1;
		st->nvec++;
		st->hasws = 1;
		return 1;
	}
	/* the mask of the if: the lanes' comparison (only the jnz or a sel0 uses it) */
	if (tn >= 0 && (lanecmp(ins->op) >= 0 || fcmpcls(ins->op) >= 0) && fn->tmp[tn].nuse == 1 &&
	    (lp->hascond ? req(to, lp->cond) : issel0(fn, tn))) {
		int ck = fcmpcls(ins->op) >= 0 ? fcmpcls(ins->op) : Kw;
		kind = ck == Kw ? LW : ck == Ks ? LS : LD;
		if ((ck == Kw ? lanecmp(ins->op) : flanecmp(ins->op)) < 0)
			return 0;
		nlane = 0;
		a[0] = a0;
		a[1] = a1;
		for (j=0; j<2; j++) {
			if (rtype(a[j]) == RTmp && lp->lane[a[j].val] == kind)
				nlane++;
			else if (isinv(fn, lp, a[j], ck) || (rtype(a[j]) == RCon && conint(fn, a[j], &c)))
				;
			else
				return 0;
		}
		if (nlane == 0)
			return 0;
		lp->lane[tn] = LM;
		lp->dch[tn] = 1;
		st->nvec++;
		st->hasws = 1;
		return 1;
	}
	/* arithmetic on lanes */
	k = ins->cls;
	kind = k == Kw ? LW : k == Ks ? LS : k == Kd ? LD : LNone;
	if (kind == LNone || vecop(ins->op, kind) == -1 || tn < 0)
		return 0;
	a[0] = a0;
	a[1] = a1;
	nlane = 0;
	for (j=0; j<2; j++) {
		if (rtype(a[j]) == RTmp && lp->lane[a[j].val] == kind) {
			nlane++;
			if (req(a[j], lp->i))
				lp->idata = 1;
		}
		else if (isinv(fn, lp, a[j], k) || (rtype(a[j]) == RCon && conint(fn, a[j], &c)))
			;
		else
			return 0;
	}
	if (nlane == 0)
		return 0;
	lp->lane[tn] = kind;
	lp->dch[tn] = 1;
	st->nvec++;
	if (kind == LD)
		st->hasd = 1;
	else
		st->hasws = 1;
	return 1;
}

/* a lane comparison: its kind, or -1 (signed, w) */
enum { CEq, CNe, CLt, CLe, CGt, CGe };

static int
lanecmp(int op)
{
	switch (op) {
	case Oceqw: return CEq;
	case Ocnew: return CNe;
	case Ocsltw: return CLt;
	case Ocslew: return CLe;
	case Ocsgtw: return CGt;
	case Ocsgew: return CGe;
	}
	return -1;
}

/* the join's phis: each is a select of two lanes (or invariants) of the same width */
static int
classifyjoin(Fn *fn, Loop *lp, struct Stats *st)
{
	Phi *p;
	int a, kd;
	int64_t c;
	Ref r;

	for (p=lp->join->phi; p; p=p->link) {
		if (p->narg != 2)
			return 0;
		kd = p->cls == Kw ? LW : p->cls == Ks ? LS : p->cls == Kd ? LD : LNone;
		if (kd == LNone)
			return 0;
		for (a=0; a<2; a++) {
			r = p->arg[a];
			if (rtype(r) == RTmp && lp->lane[r.val] == kd)
				;
			else if (isinv(fn, lp, r, p->cls) || (rtype(r) == RCon && conint(fn, r, &c)))
				;
			else
				return 0;
		}
		lp->lane[p->to.val] = kd;
		lp->dch[p->to.val] = 1;
		st->nvec++;
		if (kd == LD)
			st->hasd = 1;
		else
			st->hasws = 1;
	}
	return 1;
}

/* a float comparison (ordered): its kind as for lanecmp, or -1 */
static int
flanecmp(int op)
{
	switch (op) {
	case Oceqs: case Oceqd: return CEq;
	case Oclts: case Ocltd: return CLt;
	case Ocles: case Ocled: return CLe;
	case Ocgts: case Ocgtd: return CGt;
	case Ocges: case Ocged: return CGe;
	}
	return -1;
}

/* the operand class of a float compare (Ks or Kd by its name), or -1 */
static int
fcmpcls(int op)
{
	switch (op) {
	case Oceqs: case Oclts: case Ocles: case Ocgts: case Ocges: return Ks;
	case Oceqd: case Ocltd: case Ocled: case Ocgtd: case Ocged: return Kd;
	}
	return -1;
}

/* a comparison whose only use is the sel0 that ifopt makes of a select */
static int
issel0(Fn *fn, int tn)
{
	Use *u;

	if (fn->tmp[tn].nuse != 1)
		return 0;
	u = fn->tmp[tn].use;
	return u->type == UIns && u->u.ins->op == Osel0;
}

/* the signed compare of the exit test, its kind (see Loop.cmpop), or -1 */
static int
cmpkind(int op)
{
	switch (op) {
	case Ocsltw: case Ocsltl: return 0;
	case Ocslew: case Ocslel: return 1;
	case Ocsgtw: case Ocsgtl: return 2;
	case Ocsgew: case Ocsgel: return 3;
	}
	return -1;
}

/* the step of the latch value i2: +1 for i + 1, -1 for i - 1 or i - 1 as sub; 0 for anything else */
static int64_t
latchstep(Fn *fn, Loop *lp, Ins *ins)
{
	int64_t c;

	if (ins->cls != lp->ivcls || !req(ins->arg[0], lp->i) || !conint(fn, ins->arg[1], &c))
		return 0;
	if (ins->op == Oadd)
		return c;
	if (ins->op == Osub)
		return -c;
	return 0;
}

/* find and check the loop headed by H; fills lp, true when H heads a loop to vectorize */
static int
findloop(Fn *fn, Blk *H, Loop *lp)
{
	Blk *B, *L, *P, *b;
	Phi *ph, *p;
	Ins *cmp, *ins;
	struct Stats st;
	uint k, t, nt, nb, j;
	int ia, found, nr, cmpop;
	Use *u;

	memset(&st, 0, sizeof st);
	/* the header's one instruction is its compare (source locations, dbgloc, aside: -g does not change the code) */
	cmp = 0;
	for (ins=H->ins; ins<&H->ins[H->nins]; ins++)
		if (ins->op != Odbgloc && ins->op != Onop) {
			if (cmp)
				return rej(__LINE__);
			cmp = ins;
		}
	if (H->jmp.type != Jjnz || H->s1 == H || H->s2 == H || H->npred != 2 || !cmp || !H->phi)
		return rej(__LINE__);
	cmpop = cmpkind(cmp->op);
	if (cmpop < 0 || (cmp->cls != Kw && cmp->cls != Kl) || !req(H->jmp.arg, cmp->to))
		return rej(__LINE__);
	if (fn->tmp[cmp->to.val].nuse != 1)
		return rej(__LINE__);
	if (rtype(cmp->arg[1]) == RCon && fn->con[cmp->arg[1].val].type != CBits)
		return rej(__LINE__);
	if (rtype(cmp->arg[1]) != RTmp && rtype(cmp->arg[1]) != RCon)
		return rej(__LINE__);
	/* the induction phi: the one the comparison tests */
	ph = 0;
	for (p=H->phi; p; p=p->link)
		if (req(p->to, cmp->arg[0]))
			ph = p;
	if (!ph || ph->narg != 2 || ph->cls != cmp->cls)
		return rej(__LINE__);

	/* the body: a chain of blocks with one predecessor each, up to the latch (which jumps back to H); an if
	 * may sit in it, as a diamond or a triangle, that meets in a join block with phis */
	lp->nbody = 0;
	lp->hascond = 0;
	lp->lastsel = 0;
	lp->nmask = 0;
	lp->cb = lp->tb = lp->fb = lp->join = 0;
	B = H->s1;
	for (;;) {
		if (!B || B == H || lp->nbody >= NBODY-4)
			return rej(__LINE__);
		if (B->jmp.type == Jjnz) {
			Blk *Tb = B->s1, *Fb = B->s2, *J;
			if (lp->hascond || B->npred != 1 || B->phi || Tb->npred != 1 || Tb->phi || Tb->jmp.type != Jjmp)
				return rej(__LINE__);
			if (Fb != Tb && Fb->jmp.type == Jjmp && Fb->npred == 1 && !Fb->phi && Fb->s1 == Tb->s1) {
				J = Tb->s1;	/* a diamond */
				lp->fb = Fb;
			} else if (Fb == Tb->s1) {
				J = Fb;		/* a triangle: the false path is the condition's own edge */
				lp->fb = 0;
			} else
				return rej(__LINE__);
			if (J == H || J->npred != 2 || rtype(B->jmp.arg) != RTmp)
				return rej(__LINE__);
			lp->hascond = 1;
			lp->cb = B;
			lp->tb = Tb;
			lp->join = J;
			lp->cond = B->jmp.arg;
			lp->guard[lp->nbody] = 0;
			lp->body[lp->nbody++] = B;
			lp->guard[lp->nbody] = 1;
			lp->body[lp->nbody++] = Tb;
			if (lp->fb) {
				lp->guard[lp->nbody] = 2;
				lp->body[lp->nbody++] = lp->fb;
			}
			B = J;
			continue;
		}
		if (B->jmp.type != Jjmp)
			return rej(__LINE__);
		if (B == lp->join ? B->npred != 2 : (B->npred != 1 || B->phi))
			return rej(__LINE__);
		lp->guard[lp->nbody] = 0;
		lp->body[lp->nbody++] = B;
		if (B->s1 == H)
			break;
		B = B->s1;
	}
	L = lp->body[lp->nbody-1];
	if (H->pred[0] == L)
		P = H->pred[1];
	else if (H->pred[1] == L)
		P = H->pred[0];
	else
		return rej(__LINE__);
	if (P->jmp.type == Jjtab || (P->s1 != H && P->s2 != H))
		return rej(__LINE__);
	if (ph->blk[0] == P)
		ia = 0;
	else if (ph->blk[1] == P)
		ia = 1;
	else
		return rej(__LINE__);
	if (ph->blk[1-ia] != L)
		return rej(__LINE__);

	lp->H = H;
	lp->P = P;
	lp->L = L;
	lp->ph = ph;
	lp->ia = ia;
	lp->i = ph->to;
	lp->ivcls = cmp->cls;
	lp->cmpop = cmpop;
	lp->ivstep = cmpop <= 1 ? 1 : -1;
	lp->lat = ph->arg[1-ia];
	lp->n = cmp->arg[1];
	lp->vf = 0;
	lp->wide = 0;
	lp->dbl = 0;
	lp->rvv = 0;
	lp->nbref = 0;
	lp->nacc = 0;
	nt = fn->ntmp;
	nb = fn->nblk;
	lp->nt = nt;
	lp->inl = emalloc(nt);
	lp->dch = emalloc(nt);
	lp->idx = emalloc(nt);
	lp->adr = emalloc(nt);
	lp->strd = emalloc(nt);
	lp->anystrd = 0;
	lp->idata = 0;
	lp->lane = emalloc(nt);
	lp->step = emalloc(nt * sizeof lp->step[0]);
	lp->ioff = emalloc(nt * sizeof lp->ioff[0]);
	lp->base = emalloc(nt * sizeof lp->base[0]);
	lp->inb = emalloc(nb);
	lp->map = emalloc(nt * sizeof lp->map[0]);
	lp->redof = emalloc(nt * sizeof lp->redof[0]);

	/* the reductions: the other phis of H, each with an entry from P and one from L */
	nr = 0;
	for (p=H->phi; p; p=p->link) {
		if (p == ph)
			continue;
		if (p->narg != 2 || nr == NRED || !(p->cls == Kw || (vecassoc && (p->cls == Ks || p->cls == Kd))))
			return rej(__LINE__);
		lp->redcls[nr] = p->cls;
		if (!((p->blk[0] == P && p->blk[1] == L) || (p->blk[0] == L && p->blk[1] == P)))
			return rej(__LINE__);
		lp->redph[nr] = p;
		lp->redinit[nr] = p->blk[0] == P ? p->arg[0] : p->arg[1];
		lp->redlat[nr] = p->blk[0] == L ? p->arg[0] : p->arg[1];
		if (rtype(lp->redlat[nr]) != RTmp)
			return rej(__LINE__);
		nr++;
	}
	lp->nred = nr;

	for (k=0; k<lp->nbody; k++)
		lp->inb[lp->body[k]->id] = 1;
	lp->inb[H->id] = 1;

	lp->inl[cmp->to.val] = 1;
	lp->idx[lp->i.val] = 1;
	lp->step[lp->i.val] = 1;
	lp->ioff[lp->i.val] = 0;
	if (lp->ivcls == Kw)
		lp->lane[lp->i.val] = LW;	/* usable as a w lane (vector lanes iv + j) */
	/* the mode: an index stepping by one, or a 64-bit pointer stepping by 4 or 8 bytes (its accesses are i itself) */
	{
		int64_t lc = 0;
		for (k=0; k<lp->nbody && !lc; k++)
			for (ins=lp->body[k]->ins; ins<&lp->body[k]->ins[lp->body[k]->nins]; ins++)
				if (req(ins->to, lp->lat)) {
					lc = latchstep(fn, lp, ins);
					break;
				}
		if (lc == 1 || lc == -1) {
			lp->ptr = 0;
			lp->unit = 1;
		} else if (lp->ivcls == Kl && (lc == 4 || lc == -4 || lc == 8 || lc == -8)) {
			lp->ptr = 1;
			lp->unit = lc < 0 ? -lc : lc;
		} else
			return rej(__LINE__);
		if ((lc > 0) != (lp->ivstep > 0))
			return rej(__LINE__);	/* the latch must go the way the exit test runs */
		lp->step[lp->i.val] = lp->ptr ? lc : 1;
		lp->adr[lp->i.val] = lp->ptr;
	}
	for (p=H->phi; p; p=p->link)
		lp->inl[p->to.val] = 1;
	for (k=0; k<lp->nbody; k++) {
		b = lp->body[k];
		for (p=b->phi; p; p=p->link)
			lp->inl[p->to.val] = 1;
		for (ins=b->ins; ins<&b->ins[b->nins]; ins++)
			if (rtype(ins->to) == RTmp)
				lp->inl[ins->to.val] = 1;
	}
	/* a reduction's accumulator, and its latch value */
	for (k=0; k<(uint)nr; k++) {
		lp->redof[lp->redph[k]->to.val] = k+1;
		lp->redof[lp->redlat[k].val] = -(int)(k+1);
		lp->redseen[k] = 0;
	}
	/* the bound is loop-invariant: the vector header tests it */
	if (rtype(lp->n) == RTmp && (lp->inl[lp->n.val] || fn->tmp[lp->n.val].cls != lp->ivcls))
		return rej(__LINE__);

	/* the body */
	found = 0;
	for (k=0; k<lp->nbody; k++) {
		b = lp->body[k];
		if (b == lp->join && !classifyjoin(fn, lp, &st))
			return rej(__LINE__);
		for (ins=b->ins; ins<&b->ins[b->nins]; ins++) {
			if (ins->op == Onop || ins->op == Odbgloc)
				continue;
			if (req(ins->to, lp->lat)) {
				if (latchstep(fn, lp, ins) != lp->ivstep * lp->unit)
					return rej(__LINE__);
				found = 1;
				continue;
			}
			if (!classify(fn, lp, ins, &st)) {
				if (debug['V'])
					fprintf(stderr, "vec: ins %s (cls %d) to %d refused\n", optab[ins->op].name, ins->cls, rtype(ins->to)==RTmp ? (int)ins->to.val : -1);
				return rej(__LINE__);
			}
		}
	}
	if (!found || st.nvec == 0 || st.nld + st.nst == 0)
		return rej(__LINE__);
	for (k=0; k<(uint)nr; k++)
		if (!lp->redseen[k])
			return rej(__LINE__);
	if (lp->hascond) {
		if (lp->lane[lp->cond.val] != LM || lp->anystrd)
			return rej(__LINE__);	/* the condition is a comparison in the body; strided accesses are not conditional */
		for (k=0; k<lp->nbody; k++)
			if (lp->guard[k])
				for (ins=lp->body[k]->ins; ins<&lp->body[k]->ins[lp->body[k]->nins]; ins++)
					if (rtype(ins->to) == RTmp && lp->redof[ins->to.val] < 0)
						return rej(__LINE__);	/* a reduction in a conditional path */
	}
	if (st.hasd && st.hasws && !st.conv)
		return rej(__LINE__);	/* mixed widths only through the conversions */
	lp->vf = st.hasd ? 2 : 4;
	/* -Y with doubles only: four lanes in ymm (the int and float paths keep their own lane counts) */
	lp->dbl = st.hasd && !st.hasws && vecavx && wideok() && !st.conv && !lp->anystrd && !lp->idata;
	if (lp->dbl)
		lp->vf = 4;
	/* -Y: 256-bit vectors (8 int32 or float32 lanes) for a loop of element-wise ops only: no double, conversion,
	 * reduction, condition, mask, stride-2 access, or induction as data (the lane-index buffer is four lanes) */
	lp->wide = vecavx && wideok() && !st.conv && !lp->anystrd && !lp->idata && (!st.hasd || lp->dbl);
	if (lp->wide && !lp->dbl)
		lp->vf = 8;
	/* rv64 (RVV): the same loops, four lanes; any other loop stays out (the rv64 emitter has no SSE forms) */
	lp->rvv = vecavx && strcmp(T.name, "rv64") == 0 && !(st.hasd && st.hasws && !st.conv);
	if (strcmp(T.name, "rv64") == 0 && !lp->rvv)
		return rej(__LINE__);
	lp->nst = st.nst;
	for (t=Tmp0; t<nt; t++)
		if (lp->lane[t] == LM)
			lp->nmask++;
	/* the cost model: the scalar iteration (per lane) against the vector one, with the vector loop's
	 * overhead and the runtime overlap tests; and no vector loop for a constant bound under two vectors */
	{
		int64_t sc = 2, vc = 4, cst;

		for (k=0; k<lp->nbody; k++) {
			b = lp->body[k];
			for (ins=b->ins; ins<&b->ins[b->nins]; ins++) {
				if (ins->op == Onop || ins->op == Odbgloc || req(ins->to, lp->lat))
					continue;
				sc++;
				if (ins->op == Omul && ins->cls == Kw)
					vc += 7;	/* the SSE2 sequence (mulw) */
				else if (ins->op == Osel1)
					vc += 3;
				else if ((isload(ins->op) || ins->op == Oloadsw) && isadr(lp, ins->arg[0]) && lp->strd[ins->arg[0].val])
					vc += 4;	/* two loads and a shuffle */
				else if (isstore(ins->op) && isadr(lp, ins->arg[1]) && lp->strd[ins->arg[1].val])
					vc += 8;	/* the merge with the odd lanes */
				else
					vc += 1;
			}
		}
		if (lp->nst > 0 && lp->nbref > 1)
			vc += 4 * lp->nbref * (lp->nbref - 1);	/* the runtime overlap tests */
		if (lp->hascond)
			vc += 2;
		/* a constant bound is the trip count only for a count up from 0 (a down count's bound is not) */
		if (lp->ivstep > 0 && rtype(lp->n) == RCon && conint(fn, lp->n, &cst) && cst < 2 * lp->vf)
			return rej(__LINE__);	/* too few iterations for a vector loop */
		/* a stride-2 window of two doubles is two vector loads (as the scalar code has) and an unpack: no more
		 * memory accesses than the scalar loop, so the cost estimate's extra shuffle cost does not refuse it */
		if (!veccost && !(lp->anystrd && lp->vf == 2 && !st.conv) && vc > sc * lp->vf) {
			if (debug['V'])
				fprintf(stderr, "vec: %s: not profitable: vector cost %lld, scalar %lld x %d lanes\n",
					fn->name, (long long)vc, (long long)sc, lp->vf);
			return rej(__LINE__);
		}
	}
	if (lp->idata && lp->vf != 4)
		return rej(__LINE__);	/* the induction's lanes are four w lanes */
	if (lp->anystrd && (lp->ivstep < 0 || lp->ptr))
		return rej(__LINE__);	/* the stride-2 windows are taken counting up, and as indices only */
	if (lp->ptr && lp->idata)
		return rej(__LINE__);	/* the induction as a value is an index's */
	/* a store and another access of its base: their distance in elements is 0, or at least VF */
	for (k=0; k<(uint)lp->nacc; k++) {
		int64_t d, sz;
		int q;

		if (!lp->acc_st[k])
			continue;
		sz = lp->bsz[lp->acc_base[k]];
		for (q=0; q<lp->nacc; q++) {
			if (q == (int)k || lp->acc_base[q] != lp->acc_base[k])
				continue;
			d = lp->acc_off[k] - lp->acc_off[q];
			if (d == 0)
				continue;
			if (d % sz != 0)
				return rej(__LINE__);
#ifndef VEC_FAULT	/* tools/test-vecchk.sh: a vectorizer that forgets this check, for chkloop to catch */
			if ((d < 0 ? -d : d) / sz < lp->vf)
				return rej(__LINE__);
#endif
		}
	}

	/* a value of the body is used only in the body; the latch's use is in H's phi */
	for (t=Tmp0; t<nt; t++) {
		if (!lp->dch[t])
			continue;
		for (j=0, u=fn->tmp[t].use; j<fn->tmp[t].nuse; j++, u++)
			if (u->bid >= nb || !lp->inb[u->bid])
				return rej(__LINE__);
	}
	return 1;
}

/* build: the instructions of the block being made, in order (idup copies them) */
static Ins *ib;
static uint nib;
/* build: the broadcasts of invariants, made in P (they dominate the loop): they run once per entry of the loop,
 * not per vector, so the body does not rebuild them. The body reuses the vector in a register. */
static Ins *pib;
static uint npib;
static int vecw;	/* build: the loop being built is wide (lp->wide): its vector ops are the 256-bit ones */
static int vecr;	/* build: the loop being built is an RVV one (lp->rvv): its vector ops are the generic ones */

/* the targets with the 256-bit forms: the amd64 SysV ABI (and Apple's), whose xmm registers are all caller-saved */
static int
wideok(void)
{
	return strcmp(T.name, "amd64_sysv") == 0 || strcmp(T.name, "amd64_apple") == 0;
}

/* the 256-bit form of a vector op of a wide loop */
static int
wideop(int op)
{
	switch (op) {
	case Ovecload:   return Ovecload256;
	case Ovecstore: return Ovecstore256;
	case Ovecbcastw: return Ovecbcastw256;
	case Ovecbcasts: return Ovecbcasts256;
	case Ovecaddw:  return Ovecaddw256;
	case Ovecsubw:  return Ovecsubw256;
	case Ovecmulw:  return Ovecmulw256;
	case Ovecandw:  return Ovecandw256;
	case Ovecorw:   return Ovecorw256;
	case Ovecxorw:  return Ovecxorw256;
	case Ovecadds:  return Ovecadds256;
	case Ovecsubs:  return Ovecsubs256;
	case Ovecmuls:  return Ovecmuls256;
	case Ovecdivs:  return Ovecdivs256;
	case Ovecceqw: return Ovecceqw256;
	case Ovecgtw:  return Ovecgtw256;
	case Ovecandn: return Ovecandn256;
	case Ovecfeqs: return Ovecfeqs256;
	case Ovecflts: return Ovecflts256;
	case Ovecfles: return Ovecfles256;
	case Ovecaddd: return Ovecaddd256;
	case Ovecsubd: return Ovecsubd256;
	case Ovecmuld: return Ovecmuld256;
	case Ovecdivd: return Ovecdivd256;
	case Ovecbcastd: return Ovecbcastd256;
	case Ovecfeqd: return Ovecfeqd256;
	case Ovecfltd: return Ovecfltd256;
	case Ovecfled: return Ovecfled256;
	}
	return op;
}

static void
push(int op, int cls, Ref to, Ref a0, Ref a1)
{
	vgrow(&ib, nib+1);
	if (vecw)
		op = wideop(op);
	ib[nib++] = (Ins){.op = op, .cls = cls, .to = to, .arg = {a0, a1}};
}

static void
pushp(int op, int cls, Ref to, Ref a0, Ref a1)
{
	vgrow(&pib, npib+1);
	if (vecw)
		op = wideop(op);
	pib[npib++] = (Ins){.op = op, .cls = cls, .to = to, .arg = {a0, a1}};
}

static Ref
newvec(Fn *fn)
{
	Ref v;

	v = newtmp("vec", Kd, fn);
	fn->tmp[v.val].vec = vecw ? 2 : 1;
	if (vecw || vecr)
		fn->widevec = 1;
	return v;
}

/* a phi of two entries */
static Phi *
mkphi(Ref to, int cls, Blk *b0, Ref a0, Blk *b1, Ref a1)
{
	Phi *p;

	p = alloc(sizeof *p);
	p->to = to;
	p->cls = cls;
	p->narg = 2;
	p->visit = 0;
	p->link = 0;
	p->arg = vnew(2, sizeof p->arg[0], PFn);
	p->blk = vnew(2, sizeof p->blk[0], PFn);
	p->arg[0] = a0;
	p->blk[0] = b0;
	p->arg[1] = a1;
	p->blk[1] = b1;
	return p;
}

/* the low 32 bits of the lanes' products, with SSE2 only: pmuludq on the even lanes and on the odd lanes (shifted
 * down), then the low halves packed and interleaved */
static Ref
mulw(Fn *fn, Ref a, Ref b)
{
	Ref t1, as, bs, t2, x, y, r;

	if (vecw || vecr) {
		/* 32-bit lanes: vpmulld (amd64) or vmul.vv (rv64) */
		r = newvec(fn);
		push(Ovecmulw, Kd, r, a, b);
		return r;
	}
	t1 = newvec(fn);
	push(Ovecmuludq, Kd, t1, a, b);
	as = newvec(fn);
	push(Ovecsrlq32, Kd, as, a, R);
	bs = newvec(fn);
	push(Ovecsrlq32, Kd, bs, b, R);
	t2 = newvec(fn);
	push(Ovecmuludq, Kd, t2, as, bs);
	x = newvec(fn);
	push(Ovecpack02, Kd, x, t1, R);
	y = newvec(fn);
	push(Ovecpack02, Kd, y, t2, R);
	r = newvec(fn);
	push(Ovecunpckl32, Kd, r, x, y);
	return r;
}

/* an address or index operand: the vector loop's clone of it, or the operand itself */
static Ref
cloneref(Loop *lp, Ref r)
{
	if (rtype(r) == RTmp && r.val < lp->nt && (lp->idx[r.val] || lp->adr[r.val]))
		return lp->map[r.val];
	return r;
}

/* a lane operand: a lane, the broadcast of an invariant, or the broadcast of a constant */
static Ref
laneop(Fn *fn, Loop *lp, Ref r, int cls, int kind)
{
	Ref s, v;
	int bop;

	if (req(r, lp->i))
		return lp->vi;	/* the induction as a value: its vector */
	if (rtype(r) == RTmp && r.val < lp->nt && lp->lane[r.val])
		return lp->map[r.val];
	if (rtype(r) == RTmp && r.val < lp->nt && !req(lp->map[r.val], R))
		return lp->map[r.val];	/* the broadcast of an invariant, already made */
	bop = kind == LW ? Ovecbcastw : kind == LS ? Ovecbcasts : Ovecbcastd;
	if (rtype(r) == RTmp) {
		s = r;
	} else {
		s = newtmp("vec", cls, fn);
		pushp(Ocopy, cls, s, r, R);
	}
	v = newvec(fn);
	pushp(bop, Kd, v, s, R);
	if (rtype(r) == RTmp && r.val < lp->nt)
		lp->map[r.val] = v;
	return v;
}

/* a long of an index or the bound: a constant (of class c), a long temporary, or a w one, extended */
static Ref
asl(Fn *fn, Ref r, int c)
{
	Ref t;
	int64_t v;

	if (conint(fn, r, &v)) {
		t = newtmp("vec", Kl, fn);
		push(Ocopy, Kl, t, getcon(c == Kw ? (int32_t)v : v, fn), R);
		return t;
	}
	if (fn->tmp[r.val].cls == Kl)
		return r;
	t = newtmp("vec", Kl, fn);
	push(Oextsw, Kl, t, r, R);
	return t;
}

/* the bytes [lo, hi) an array base is accessed in by the loop, a superset: from init to the bound */
static void
span(Fn *fn, Loop *lp, Ref base, int size, Ref il, Ref nl, Ref *lo, Ref *hi)
{
	Ref x, y, o1, o2, t;

	if (lp->ivstep > 0) {
		x = il;		/* init, then up to n */
		y = nl;
	} else {
		x = nl;		/* n, then down to init */
		y = il;
	}
	o1 = newtmp("vec", Kl, fn);
	push(Omul, Kl, o1, x, getcon(size, fn));
	*lo = newtmp("vec", Kl, fn);
	push(Oadd, Kl, *lo, base, o1);
	if (lp->ivstep > 0) {
		t = y;
	} else {
		t = newtmp("vec", Kl, fn);
		push(Oadd, Kl, t, y, getcon(1, fn));
	}
	o2 = newtmp("vec", Kl, fn);
	push(Omul, Kl, o2, t, getcon(size, fn));
	*hi = newtmp("vec", Kl, fn);
	push(Oadd, Kl, *hi, base, o2);
}

/* the overlap test of the stored bases with the others: their spans are disjoint */
static Ref
overlaps(Fn *fn, Loop *lp, Ref init)
{
	Ref nl, il, s, x, los, his, lox, hix, c1, c2, o, ov, sum;
	int a, b2;

	nl = asl(fn, lp->n, lp->ivcls);
	il = asl(fn, init, lp->ivcls);
	ov = R;
	for (a=0; a<lp->nbref; a++) {
		if (!lp->bst[a])
			continue;
		for (b2=0; b2<lp->nbref; b2++) {
			if (b2 == a)
				continue;
			s = lp->bref[a];
			x = lp->bref[b2];
			span(fn, lp, s, lp->bsz[a], il, nl, &los, &his);
			span(fn, lp, x, lp->bsz[b2], il, nl, &lox, &hix);
			/* [los, his) and [lox, hix) overlap when los < hix and lox < his */
			c1 = newtmp("vec", Kw, fn);
			push(Ocsltl, Kl, c1, los, hix);
			c2 = newtmp("vec", Kw, fn);
			push(Ocsltl, Kl, c2, lox, his);
			o = newtmp("vec", Kw, fn);
			push(Oand, Kw, o, c1, c2);
			if (req(ov, R))
				ov = o;
			else {
				sum = newtmp("vec", Kw, fn);
				push(Oor, Kw, sum, ov, o);
				ov = sum;
			}
		}
	}
	return ov;
}

/* the mask of a lane comparison of two vectors (all ones where it holds) */
static Ref
vcmp(Fn *fn, Loop *lp, int kind, int op, Ref a, Ref b)
{
	Ref t, r;

	if (kind == LS || kind == LD) {
		/* ordered float compares: a > b is b < a, a >= b is b <= a */
		int d = kind == LD;
		int lop = op == CEq ? (d ? Ovecfeqd : Ovecfeqs) : 0;
		Ref x = a, y = b;
		if (op == CGt || op == CGe) {
			x = b;
			y = a;
		}
		if (op == CEq)
			lop = d ? Ovecfeqd : Ovecfeqs;
		else if (op == CLt || op == CGt)
			lop = d ? Ovecfltd : Ovecflts;
		else
			lop = d ? Ovecfled : Ovecfles;
		t = newvec(fn);
		push(lop, Kd, t, x, y);
		return t;
	}
	switch (op) {
	case CEq:
		t = newvec(fn);
		push(Ovecceqw, Kd, t, a, b);
		return t;
	case CNe:
		t = newvec(fn);
		push(Ovecceqw, Kd, t, a, b);
		r = newvec(fn);
		push(Ovecxorw, Kd, r, t, lp->vones);
		return r;
	case CGt:
		t = newvec(fn);
		push(Ovecgtw, Kd, t, a, b);
		return t;
	case CLt:
		t = newvec(fn);
		push(Ovecgtw, Kd, t, b, a);
		return t;
	case CGe:	/* a >= b: not b > a */
		t = newvec(fn);
		push(Ovecgtw, Kd, t, b, a);
		r = newvec(fn);
		push(Ovecxorw, Kd, r, t, lp->vones);
		return r;
	default:	/* CLe: not a > b */
		t = newvec(fn);
		push(Ovecgtw, Kd, t, a, b);
		r = newvec(fn);
		push(Ovecxorw, Kd, r, t, lp->vones);
		return r;
	}
}

/* m ? a : b, lane by lane: (a & m) | (~m & b) */
static Ref
vsel(Fn *fn, Ref m, Ref a, Ref b)
{
	Ref t1, t2, r;

	t1 = newvec(fn);
	push(Ovecandw, Kd, t1, a, m);
	t2 = newvec(fn);
	push(Ovecandn, Kd, t2, m, b);
	r = newvec(fn);
	push(Ovecorw, Kd, r, t1, t2);
	return r;
}

/* the 16-byte buffer of the induction lanes: an alloc16 at the start of the entry block, made once per function */
static Ref vbuf;
static int vbufset;

static Ref
getbuf(Fn *fn)
{
	Blk *s;
	Ins a;

	if (vbufset)
		return vbuf;
	s = fn->start;
	vbuf = newtmp("vec", Kl, fn);
	a = (Ins){.op = Oalloc16, .cls = Kl, .to = vbuf, .arg = {getcon(16, fn), R}};
	vgrow(&s->ins, s->nins+1);
	memmove(s->ins+1, s->ins, s->nins * sizeof s->ins[0]);
	s->ins[0] = a;
	s->nins++;
	vbufset = 1;
	return vbuf;
}

static void
build(Fn *fn, Loop *lp)
{
	Blk *Hv, *Bv, *Chk, *Rd, *P, *H, *b, *X;
	Phi *ph, *p, *hp, *vp, *sp;
	Ref iv, ivn, tt, cc, vb, init, t, t2, e, c, a0, a1, ov, val;
	int64_t delta;
	Ins *ins;
	uint k, j;
	int a, kind, check, nred, rk;

	H = lp->H;
	P = lp->P;
	ph = lp->ph;
	nred = lp->nred;
	/* a test is needed when the loop stores and touches some other base too */
	check = lp->nst > 0 && lp->nbref > 1;

	Hv = newblk();
	Bv = newblk();
	Chk = check ? newblk() : 0;
	Rd = nred ? newblk() : 0;
	iv = newtmp("vec", lp->ivcls, fn);
	ivn = newtmp("vec", lp->ivcls, fn);
	tt = newtmp("vec", lp->ivcls, fn);
	cc = newtmp("vec", Kw, fn);
	/* the lowest index of the vector: iv when counting up, iv - (VF-1) when counting down */
	vb = lp->ivstep > 0 ? iv : newtmp("vec", lp->ivcls, fn);
	init = ph->arg[lp->ia];

	/* the identity vector of each reduction, set up at P: 0, or all ones for and */
	nib = 0;
	if (lp->anystrd && !lp->rvv) {
		/* the stride-2 stores merge with the old lanes: zero, and the odd lanes' mask (all ones there) */
		Ref zc, oc, zv, ov1;
		zc = newtmp("vec", Kw, fn);
		push(Ocopy, Kw, zc, getcon(0, fn), R);
		zv = newvec(fn);
		push(Ovecbcastw, Kd, zv, zc, R);
		oc = newtmp("vec", Kw, fn);
		push(Ocopy, Kw, oc, getcon(-1, fn), R);
		ov1 = newvec(fn);
		push(Ovecbcastw, Kd, ov1, oc, R);
		lp->strz = zv;
		lp->strodd = newvec(fn);
		/* the odd dwords (or doubles) of zero and ones: [0, -1, 0, -1] or [0, -1] */
		push(lp->vf == 2 ? Ovecunpckhpd : Ovecunpckh32, Kd, lp->strodd, zv, ov1);
	}
	for (k=0; k<(uint)nred; k++) {
		/* the identity: all ones for and; zero for add, or and xor (and +0.0 for a float add) */
		c = newtmp("vec", Kw, fn);
		push(Ocopy, Kw, c, getcon(lp->redop[k] == Oand ? -1 : 0, fn), R);
		lp->redvi[k] = newvec(fn);
		push(Ovecbcastw, Kd, lp->redvi[k], c, R);
		lp->redva[k] = newvec(fn);
		lp->redhs[k] = newtmp("vec", lp->redcls[k], fn);
		lp->redvn[k] = R;
		lp->redrd[k] = R;
	}
	if (lp->hascond || lp->nmask) {
		Ref oc = newtmp("vec", Kw, fn);
		push(Ocopy, Kw, oc, getcon(-1, fn), R);
		lp->vones = newvec(fn);
		push(Ovecbcastw, Kd, lp->vones, oc, R);
	}
	if (lp->idata) {
		/* vi = the lanes iv + j at P (the first window's), with a 16-byte buffer in the entry block */
		Ref buf = getbuf(fn), sb, lj, ad, bc;
		int jj;
		sb = newtmp("vec", Kw, fn);
		push(Ocopy, Kw, sb, init, R);
		if (lp->ivstep < 0) {
			lj = newtmp("vec", Kw, fn);
			push(Osub, Kw, lj, sb, getcon(lp->vf - 1, fn));
			sb = lj;
		}
		for (jj=0; jj<4; jj++) {
			lj = newtmp("vec", Kw, fn);
			push(Oadd, Kw, lj, sb, getcon(jj, fn));
			ad = newtmp("vec", Kl, fn);
			push(Oadd, Kl, ad, buf, getcon(4*jj, fn));
			push(Ostorew, Kw, R, lj, ad);
		}
		lp->viota = newvec(fn);
		push(Ovecload, Kd, lp->viota, buf, R);
		bc = newtmp("vec", Kw, fn);
		push(Ocopy, Kw, bc, getcon(lp->vf, fn), R);
		lp->vstep = newvec(fn);
		push(Ovecbcastw, Kd, lp->vstep, bc, R);
		lp->vi = newvec(fn);
		lp->vin = newvec(fn);
	}
	if (nib) {
		vgrow(&P->ins, P->nins + nib);
		memmove(P->ins + P->nins, ib, nib * sizeof ib[0]);
		P->nins += nib;
	}

	/* block order: P, [Chk,] Hv, Bv, [Rd], then the rest */
	Bv->link = P->link;
	if (nred) {
		Rd->link = Bv->link;
		Bv->link = Rd;
	}
	Hv->link = Bv;
	if (check) {
		Chk->link = Hv;
		P->link = Chk;
	} else
		P->link = Hv;

	/* the body, on the lanes: Bv */
	npib = 0;
	memset(lp->map, 0, lp->nt * sizeof lp->map[0]);
	lp->map[lp->i.val] = vb;
	for (k=0; k<(uint)nred; k++)
		lp->map[lp->redph[k]->to.val] = lp->redva[k];
	nib = 0;
	if (!req(vb, iv))
		push(Osub, lp->ivcls, vb, iv, getcon((lp->vf - 1) * lp->unit, fn));
	for (k=0; k<lp->nbody; k++) {
		b = lp->body[k];
		if (b == lp->join) {
			/* each join phi selects its true path's lanes where the condition holds */
			for (p=b->phi; p; p=p->link) {
				int kd = p->cls == Kw ? LW : p->cls == Ks ? LS : LD;
				Ref argt = R, argf = R, vt, vf;
				int aa;

				for (aa=0; aa<2; aa++) {
					if (p->blk[aa] == lp->tb)
						argt = p->arg[aa];
					else
						argf = p->arg[aa];
				}
				vt = laneop(fn, lp, argt, p->cls, kd);
				vf = laneop(fn, lp, argf, p->cls, kd);
				lp->map[p->to.val] = vsel(fn, lp->cmask, vt, vf);
			}
		}
		for (ins=b->ins; ins<&b->ins[b->nins]; ins++) {
			if (ins->op == Onop || ins->op == Odbgloc)
				continue;
			if (req(ins->to, lp->lat))
				continue;
			if (rtype(ins->to) == RTmp && lp->lane[ins->to.val] == LM) {
				/* a condition: the lanes' comparison, its mask */
				int ck = fcmpcls(ins->op) >= 0 ? fcmpcls(ins->op) : Kw;
				Ref a0c = laneop(fn, lp, ins->arg[0], ck, ck == Kw ? LW : ck == Ks ? LS : LD);
				Ref a1c = laneop(fn, lp, ins->arg[1], ck, ck == Kw ? LW : ck == Ks ? LS : LD);
				lp->cmask = vcmp(fn, lp, ck == Kw ? LW : ck == Ks ? LS : LD,
					ck == Kw ? lanecmp(ins->op) : flanecmp(ins->op), a0c, a1c);
				lp->map[ins->to.val] = lp->cmask;
				continue;
			}
			if (ins->op == Osel0) {
				lp->selm = lp->map[ins->arg[0].val];
				continue;
			}
			if (ins->op == Osel1) {
				Ref a0s = laneop(fn, lp, ins->arg[0], Kw, LW);
				Ref a1s = laneop(fn, lp, ins->arg[1], Kw, LW);
				lp->map[ins->to.val] = vsel(fn, lp->selm, a0s, a1s);
				continue;
			}
			/* a reduction's latch: the vector accumulator, folded with its lane */
			if (rtype(ins->to) == RTmp && lp->redof[ins->to.val] < 0) {
				rk = -lp->redof[ins->to.val] - 1;
				Ref other = req(ins->arg[0], lp->redph[rk]->to) ? ins->arg[1] : ins->arg[0];
				kind = lp->redcls[rk] == Kw ? LW : lp->redcls[rk] == Ks ? LS : LD;
				a1 = laneop(fn, lp, other, lp->redcls[rk], kind);
				t = newvec(fn);
				push(vecop(ins->op, kind), Kd, t, lp->redva[rk], a1);
				lp->redvn[rk] = t;
				continue;
			}
			/* index and address arithmetic: cloned on iv */
			if (rtype(ins->to) == RTmp && (lp->idx[ins->to.val] || lp->adr[ins->to.val])) {
				t = newtmp("vec", ins->cls, fn);
				push(ins->op, ins->cls, t, cloneref(lp, ins->arg[0]), cloneref(lp, ins->arg[1]));
				lp->map[ins->to.val] = t;
				continue;
			}
			switch (ins->op) {
			case Oloadsw:
			case Oload:
				if (lp->strd[ins->arg[0].val] && lp->rvv) {
					/* RVV: the even elements of the window, by one strided load */
					t = newvec(fn);
					push(ins->op == Oload && ins->cls == Kd ? Ovecloadstd : Ovecloadst, Kd, t, cloneref(lp, ins->arg[0]), R);
					lp->map[ins->to.val] = t;
					continue;
				}
				if (lp->strd[ins->arg[0].val]) {
					/* two vectors, and the even lanes of them: the stride-2 window */
					Ref a0 = cloneref(lp, ins->arg[0]);
					Ref a16 = newtmp("vec", Kl, fn);
					Ref v0 = newvec(fn), v1 = newvec(fn);
					push(Oadd, Kl, a16, a0, getcon(16, fn));
					push(Ovecload, Kd, v0, a0, R);
					push(Ovecload, Kd, v1, a16, R);
					t = newvec(fn);
					push(lp->vf == 2 ? Ovecunpcklpd : Ovecshufe, Kd, t, v0, v1);
					lp->map[ins->to.val] = t;
					continue;
				}
				t = newvec(fn);
				/* two w lanes (the loop has doubles): the low 64 bits */
				push(ins->op == Oloadsw && lp->vf == 2 ? Ovecload8 : Ovecload, Kd, t, cloneref(lp, ins->arg[0]), R);
				lp->map[ins->to.val] = t;
				continue;
			case Ostorew:
			case Ostores:
			case Ostored:
				if (lp->guard[k]) {
					/* a store on one path: the lanes of the other path keep the old values */
					Ref x = req(ins->arg[0], lp->i) ? lp->vi : lp->map[ins->arg[0].val];
					Ref old = newvec(fn), nv;

					int w8 = ins->op == Ostorew && lp->vf == 2;
					push(w8 ? Ovecload8 : Ovecload, Kd, old, cloneref(lp, ins->arg[1]), R);
					nv = lp->guard[k] == 1 ? vsel(fn, lp->cmask, x, old) : vsel(fn, lp->cmask, old, x);
					push(w8 ? Ovecstore8 : Ovecstore, Kw, R, nv, cloneref(lp, ins->arg[1]));
					continue;
				}
				if (lp->strd[ins->arg[1].val] && lp->rvv) {
					/* RVV: the value's lanes to the even elements, by one strided store */
					push(ins->op == Ostored ? Ovecstorestd : Ovecstorest, Kw, R, req(ins->arg[0], lp->i) ? lp->vi : lp->map[ins->arg[0].val],
						cloneref(lp, ins->arg[1]));
					continue;
				}
				if (lp->strd[ins->arg[1].val]) {
					/* the value's lanes go to the even positions of two vectors; the odd ones keep their values */
					Ref a0 = cloneref(lp, ins->arg[1]);
					Ref a16 = newtmp("vec", Kl, fn);
					Ref x = req(ins->arg[0], lp->i) ? lp->vi : lp->map[ins->arg[0].val];
					Ref xs = newvec(fn), xh = newvec(fn), o0 = newvec(fn), o1 = newvec(fn);
					Ref m0 = newvec(fn), m1 = newvec(fn), out0 = newvec(fn), out1 = newvec(fn);
					int kd = lp->vf == 2;
					push(Oadd, Kl, a16, a0, getcon(16, fn));
					push(kd ? Ovecunpcklpd : Ovecunpckl32, Kd, xs, x, lp->strz);
					push(kd ? Ovecunpckhpd : Ovecunpckh32, Kd, xh, x, lp->strz);
					push(Ovecload, Kd, o0, a0, R);
					push(Ovecload, Kd, o1, a16, R);
					push(Ovecandw, Kd, m0, o0, lp->strodd);
					push(Ovecandw, Kd, m1, o1, lp->strodd);
					push(Ovecorw, Kd, out0, xs, m0);
					push(Ovecorw, Kd, out1, xh, m1);
					push(Ovecstore, Kw, R, out0, a0);
					push(Ovecstore, Kw, R, out1, a16);
					continue;
				}
				push(ins->op == Ostorew && lp->vf == 2 ? Ovecstore8 : Ovecstore, Kw, R,
					req(ins->arg[0], lp->i) ? lp->vi : lp->map[ins->arg[0].val], cloneref(lp, ins->arg[1]));
				continue;
			default:
				break;
			}
			/* the conversions of mixed lanes */
			if (ins->op == Oswtof || ins->op == Odtosi) {
				int from = ins->op == Oswtof ? Kw : Kd;
				a0 = laneop(fn, lp, ins->arg[0], from, from == Kw ? LW : LD);
				t = newvec(fn);
				push(ins->op == Oswtof ? Ovecw2d : Ovecd2w, Kd, t, a0, R);
				lp->map[ins->to.val] = t;
				continue;
			}
			kind = ins->cls == Kw ? LW : ins->cls == Ks ? LS : LD;
			a0 = laneop(fn, lp, ins->arg[0], ins->cls, kind);
			a1 = laneop(fn, lp, ins->arg[1], ins->cls, kind);
			if (vecop(ins->op, kind) == -2 && strcmp(T.name, "arm64") == 0) {
				t = newvec(fn);
				push(Ovecmulw, Kd, t, a0, a1);	/* NEON has the 32-bit lane multiply */
			} else if (vecop(ins->op, kind) == -2)
				t = mulw(fn, a0, a1);
			else {
				t = newvec(fn);
				push(vecop(ins->op, kind), Kd, t, a0, a1);
			}
			lp->map[ins->to.val] = t;
		}
	}
	/* ivn = iv + VF; vin = vi + VF (the lanes); jmp Hv */
	if (lp->idata)
		push(lp->ivstep > 0 ? Ovecaddw : Ovecsubw, Kd, lp->vin, lp->vi, lp->vstep);
	push(lp->ivstep > 0 ? Oadd : Osub, lp->ivcls, ivn, iv, getcon(lp->vf * lp->unit, fn));
	idup(Bv, ib, nib);
	if (npib) {
		vgrow(&P->ins, P->nins + npib);
		memmove(P->ins + P->nins, pib, npib * sizeof pib[0]);
		P->nins += npib;
		npib = 0;
	}
	Bv->jmp.type = Jjmp;
	Bv->s1 = Hv;
	Bv->s2 = 0;

	/* Rd: the lanes of each accumulator folded into its scalar one, then to H */
	if (nred) {
		nib = 0;
		for (k=0; k<(uint)nred; k++) {
			int rc = lp->redcls[k], sw = vecw, nl = lp->vf;
			Ref acc = lp->redva[k];
			t = lp->redhs[k];
			if (lp->rvv) {
				/* the accumulator to a buffer (one vector store), and its four lanes loaded back as scalars */
				Ref buf = getbuf(fn), ad;
				push(Ovecstore, Kw, R, acc, buf);
				for (j=0; j<(uint)nl; j++) {
					e = newtmp("vec", rc, fn);
					ad = newtmp("vec", Kl, fn);
					push(Oadd, Kl, ad, buf, getcon((rc == Kd ? 8 : 4) * j, fn));
					push(rc == Kw ? Oloadsw : Oload, rc, e, ad, R);
					t2 = newtmp("vec", rc, fn);
					push(lp->redop[k], rc, t2, t, e);
					t = t2;
				}
				lp->redrd[k] = t;
				continue;
			}
			if (lp->wide) {
				/* 256 bits to 128: the high half folded into the low one with the reduction's op, then the four
				 * lanes as for SSE (the folding ops are 128-bit: not wide) */
				Ref hi, f;
				vecw = 0;
				hi = newvec(fn);
				push(Ovecfold256, Kd, hi, acc, R);
				f = newvec(fn);
				push(vecop(lp->redop[k], rc == Kw ? LW : rc == Ks ? LS : LD), Kd, f, acc, hi);
				vecw = sw;
				acc = f;
				nl = lp->dbl ? 2 : 4;
			}
			for (j=0; j<(uint)nl; j++) {
				e = newtmp("vec", rc, fn);
				push(rc == Kw ? Ovecext0w + j : rc == Ks ? Ovecext0s + j : Ovecext0d + j, rc, e, acc, R);
				t2 = newtmp("vec", rc, fn);
				push(lp->redop[k], rc, t2, t, e);
				t = t2;
			}
			lp->redrd[k] = t;
		}
		idup(Rd, ib, nib);
		Rd->jmp.type = Jjmp;
		Rd->s1 = H;
		Rd->s2 = 0;
	}

	/* the exit of the vector loop: Rd when there are reductions, else H */
	X = nred ? Rd : Hv;

	/* H's phis: the entry from P now comes from Chk (or X); the vector loop's exit from X */
	for (p=H->phi; p; p=p->link) {
		if (p == ph)
			val = iv;
		else {
			rk = 0;
			while (lp->redph[rk] != p)
				rk++;
			val = lp->redrd[rk];
		}
		if (!check) {
			for (a=0; a<2; a++)
				if (p->blk[a] == P) {
					p->blk[a] = X;
					p->arg[a] = val;
				}
		} else {
			for (a=0; a<2; a++)
				if (p->blk[a] == P)
					p->blk[a] = Chk;
			vgrow(&p->arg, 3);
			vgrow(&p->blk, 3);
			p->arg[2] = val;
			p->blk[2] = X;
			p->narg = 3;
		}
	}

	/* Hv: iv = phi(P or Chk: init, Bv: ivn); the accumulators */
	hp = mkphi(iv, lp->ivcls, check ? Chk : P, init, Bv, ivn);
	Hv->phi = hp;
	if (lp->idata) {
		vp = mkphi(lp->vi, Kd, check ? Chk : P, lp->viota, Bv, lp->vin);
		hp->link = vp;
		hp = vp;
	}
	for (k=0; k<(uint)nred; k++) {
		vp = mkphi(lp->redva[k], Kd, check ? Chk : P, lp->redvi[k], Bv, lp->redvn[k]);
		sp = mkphi(lp->redhs[k], lp->redcls[k], check ? Chk : P, lp->redinit[k], Bv, lp->redhs[k]);
		hp->link = vp;
		vp->link = sp;
		hp = sp;
	}

	if (P->s1 == H)
		P->s1 = check ? Chk : Hv;
	if (P->s2 == H)
		P->s2 = check ? Chk : Hv;

	if (check) {
		nib = 0;
		ov = overlaps(fn, lp, init);
		idup(Chk, ib, nib);
		Chk->jmp.type = Jjnz;
		Chk->jmp.arg = ov;
		Chk->s1 = H;
		Chk->s2 = Hv;
	}

	/* Hv: tt = iv + VF; cc = tt <= n; jnz cc, Bv, X */
	nib = 0;
	/* the vector's lanes are in the loop when they all pass the exit test */
	delta = lp->cmpop == 0 ? lp->vf : lp->cmpop == 1 ? lp->vf - 1
		: lp->cmpop == 2 ? -lp->vf : -(lp->vf - 1);
	delta *= lp->unit;
	if (lp->anystrd)
		delta += 1;	/* the last window's second half ends at element 2*(vb+VF)-1 */
	push(Oadd, lp->ivcls, tt, iv, getcon(delta, fn));
	if (lp->cmpop <= 1)
		push(lp->ivcls == Kw ? Ocslew : Ocslel, lp->ivcls, cc, tt, lp->n);
	else
		push(lp->ivcls == Kw ? Ocsgew : Ocsgel, lp->ivcls, cc, tt, lp->n);
	idup(Hv, ib, nib);
	Hv->jmp.type = Jjnz;
	Hv->jmp.arg = cc;
	Hv->s1 = Bv;
	Hv->s2 = nred ? Rd : H;
	(void)rk;
	(void)j;
}

/* ---- SLP: straight-line code. A block whose only memory operations are VF stores to consecutive
 * elements of one base, whose values form one element-wise tree over loads of consecutive elements (or
 * broadcasts), is rebuilt as that tree in vector ops. Its region is tested against the loads' regions at run
 * time when they may alias (then the scalar block runs); exact same-region loads need no test. */

enum { SLPN = 24 };

typedef struct Slp Slp;
struct Slp {
	Blk *b;
	Ins **def;		/* per temporary: its definition in the block, or 0 */
	int nodes;
	int nld;		/* the loads of the tree */
	Ref lbase[SLPN];	/* their bases and byte offsets (the element size is in lsz) */
	int64_t loff[SLPN];
	int lsz[SLPN];
};

/* an address as a base and a constant byte offset, through the constant adds of the block */
static Ref
slpaddr(Fn *fn, Slp *s, Ref a, int64_t *off)
{
	int64_t c;

	*off = 0;
	for (;;) {
		Ins *d;

		if (rtype(a) != RTmp || !s->def[a.val])
			return a;
		d = s->def[a.val];
		if (d->op != Oadd || d->cls != Kl)
			return a;
		if (conint(fn, d->arg[1], &c))
			a = d->arg[0];
		else if (conint(fn, d->arg[0], &c))
			a = d->arg[1];
		else
			return a;
		*off += c;
	}
}

/* an address base is fine when it is not defined in the block, or is a copy of a value that is not:
 * such a copy is kept by the rewrite */
static int
slpbase(Slp *s, Ref base)
{
	Ins *d;

	if (rtype(base) != RTmp || !s->def[base.val])
		return 1;
	d = s->def[base.val];
	return d->op == Ocopy && !(rtype(d->arg[0]) == RTmp && s->def[d->arg[0].val]);
}

/* the lanes vals (n, all of this kind) are one tree of element-wise ops over loads and broadcasts */
static int
slpok(Fn *fn, Slp *s, Ref *vals, int n, int kind, int depth)
{
	Ins *d0;
	int j, same;
	int64_t off0, offj;
	Ref base0, basej;
	int size = kind == LD ? 8 : 4;

	if (++s->nodes > SLPN || depth > 6)
		return 0;
	same = 1;
	for (j=1; j<n; j++)
		if (!req(vals[j], vals[0]))
			same = 0;
	if (same && (rtype(vals[0]) == RCon || (rtype(vals[0]) == RTmp && !s->def[vals[0].val])))
		return 1;	/* a broadcast of a constant or of a value from before the block */
	if (rtype(vals[0]) != RTmp || !s->def[vals[0].val])
		return 0;
	d0 = s->def[vals[0].val];
	for (j=0; j<n; j++) {
		Ins *dj;

		if (rtype(vals[j]) != RTmp || !s->def[vals[j].val] || fn->tmp[vals[j].val].nuse != 1)
			return 0;
		dj = s->def[vals[j].val];
		if (dj->op != d0->op || dj->cls != d0->cls)
			return 0;
	}
	if ((d0->op == Oloadsw && kind == LW) || (d0->op == Oload && (kind == LS || kind == LD))) {
		base0 = slpaddr(fn, s, s->def[vals[0].val]->arg[0], &off0);
		if (!slpbase(s, base0))
			return 0;
		for (j=0; j<n; j++) {
			basej = slpaddr(fn, s, s->def[vals[j].val]->arg[0], &offj);
			if (!req(basej, base0) || offj != off0 + j*size)
				return 0;
		}
		if (s->nld == SLPN)
			return 0;
		s->lbase[s->nld] = base0;
		s->loff[s->nld] = off0;
		s->lsz[s->nld++] = size;
		return 1;
	}
	if (kind == LNone || (vecop(d0->op, kind) == -1 && !(kind == LW && d0->op == Omul)))
		return 0;
	{
		Ref ops[8];
		int k;

		for (k=0; k<2; k++) {
			for (j=0; j<n; j++)
				ops[j] = s->def[vals[j].val]->arg[k];
			if (!slpok(fn, s, ops, n, kind, depth+1))
				return 0;
		}
	}
	return 1;
}

static Ref
slpemit(Fn *fn, Slp *s, Ref *vals, int n, int kind)
{
	Ins *d0;
	Ref t, base0, ops[8], a0, a1;
	int j, k, same = 1;
	int64_t off0;

	for (j=1; j<n; j++)
		if (!req(vals[j], vals[0]))
			same = 0;
	if (same && (rtype(vals[0]) == RCon || !s->def[vals[0].val])) {
		Ref sc = vals[0];
		int c = kind == LW ? Kw : kind == LS ? Ks : Kd;

		if (rtype(sc) == RCon) {
			Ref cc = newtmp("vec", c, fn);
			push(Ocopy, c, cc, sc, R);
			sc = cc;
		}
		t = newvec(fn);
		push(kind == LW ? Ovecbcastw : kind == LS ? Ovecbcasts : Ovecbcastd, Kd, t, sc, R);
		return t;
	}
	d0 = s->def[vals[0].val];
	if (d0->op == Oloadsw || d0->op == Oload) {
		base0 = slpaddr(fn, s, d0->arg[0], &off0);
		{
			Ref addr = base0;
			if (off0) {
				addr = newtmp("vec", Kl, fn);
				push(Oadd, Kl, addr, base0, getcon(off0, fn));
			}
			t = newvec(fn);
			push(Ovecload, Kd, t, addr, R);
		}
		return t;
	}
	for (k=0; k<2; k++) {
		for (j=0; j<n; j++)
			ops[j] = s->def[vals[j].val]->arg[k];
		if (k == 0)
			a0 = slpemit(fn, s, ops, n, kind);
		else
			a1 = slpemit(fn, s, ops, n, kind);
	}
	t = newvec(fn);
	if (d0->op == Omul && kind == LW && strcmp(T.name, "arm64") == 0)
		push(Ovecmulw, Kd, t, a0, a1);
	else if (d0->op == Omul && kind == LW)
		t = mulw(fn, a0, a1);
	else
		push(vecop(d0->op, kind), Kd, t, a0, a1);
	return t;
}

/* is tmp t used outside block b? scans the blocks directly: the use lists are not reliable here
 * (newtmp sets nuse without allocating a list) */
static int
usedout(Fn *fn, Blk *b, int t)
{
	Blk *c;
	Phi *p;
	Ins *i;
	uint n, a;
	int k;

	for (n=0; n<fn->nblk; n++) {
		c = fn->rpo[n];
		for (p=c->phi; p; p=p->link)
			for (a=0; a<p->narg; a++)
				if (rtype(p->arg[a]) == RTmp && p->arg[a].val == t)
					return 1;
		if (c == b)
			continue;
		for (i=c->ins; i<&c->ins[c->nins]; i++)
			for (k=0; k<2; k++)
				if (rtype(i->arg[k]) == RTmp && i->arg[k].val == t)
					return 1;
		if (rtype(c->jmp.arg) == RTmp && c->jmp.arg.val == t)
			return 1;
	}
	return 0;
}

/* the block is simple: only stores, loads, constant adds, copies and vector-able arithmetic, and no value
 * of it is used outside it (the rewrite replaces the block's instructions) */
static int
slpsimple(Fn *fn, Blk *b)
{
	Ins *ins;

	for (ins=b->ins; ins<&b->ins[b->nins]; ins++) {
		int ok = ins->op == Onop || ins->op == Odbgloc || ins->op == Ocopy || ins->op == Oadd
			|| ins->op == Ostorew || ins->op == Ostores || ins->op == Ostored
			|| ins->op == Oloadsw || ins->op == Oload
			|| (ins->op == Omul && ins->cls == Kw)
			|| vecop(ins->op, ins->cls == Kw ? LW : ins->cls == Ks ? LS : ins->cls == Kd ? LD : LNone) != -1;
		if (!ok)
			return 0;
		if (rtype(ins->to) == RTmp && usedout(fn, b, ins->to.val))
			return 0;
	}
	return 1;
}


/* is t a base of the group (a copy of a value from outside the block, moved to the check block)? */
static int
slpisbase(Slp *s, Ref base0, int t)
{
	int k;

	if (req(base0, TMP(t)) || (rtype(base0) == RTmp && base0.val == t))
		return 1;
	for (k=0; k<s->nld; k++)
		if (rtype(s->lbase[k]) == RTmp && s->lbase[k].val == t)
			return 1;
	return 0;
}

/* a phi of a successor with block b as a predecessor also has bs and bv: the entry for b becomes bs, and bv gets the same value */
static void
slpphi(Blk *sx, Blk *b, Blk *bs, Blk *bv)
{
	Phi *p;
	uint a, n;

	for (p=sx->phi; p; p=p->link) {
		n = p->narg;
		for (a=0; a<n; a++)
			if (p->blk[a] == b) {
				Ref *na;
				Blk **nb;
				uint m;

				na = alloc((p->narg+1) * sizeof na[0]);
				nb = alloc((p->narg+1) * sizeof nb[0]);
				for (m=0; m<p->narg; m++) {
					na[m] = p->arg[m];
					nb[m] = p->blk[m];
				}
				na[p->narg] = p->arg[a];
				nb[p->narg] = bv;
				nb[a] = bs;
				p->arg = na;
				p->blk = nb;
				p->narg++;
				break;	/* the entry for b is now bs; bv was added at the end */
			}
	}
}

/* a store group and loads of another base: the block b tests whether their ranges overlap, and jumps to the scalar
 * block bs (the original instructions, the overlap case) or to the vector block bv (the tree). The address bases
 * (copies of values from outside) move to b, which both paths read. */
static void
slpsplit(Fn *fn, Slp *s, Blk *b, Ref *vals, int n, int kind, int size, Ref base0, int64_t o0)
{
	Ins *orig, *ocopy, *ins, *vb;
	uint norig, nvb;
	Blk *bs, *bv, *s1, *s2;
	int ojt;
	Ref ojarg, ov = R, v, addr;
	int k;

	orig = b->ins;	/* read by slpemit (through s->def) until the block's array is replaced */
	norig = b->nins;
	ocopy = vnew(norig, sizeof ocopy[0], PFn);
	memcpy(ocopy, orig, norig * sizeof orig[0]);
	ojt = b->jmp.type;
	ojarg = b->jmp.arg;
	s1 = b->s1;
	s2 = b->s2;
	bs = newblk();
	bv = newblk();

	/* bv: the copies into fixed registers, and the tree. Built first: slpemit reads the group's definitions in
	 * orig, which the block's array is about to lose. */
	nib = 0;
	for (ins=orig; ins<&orig[norig]; ins++)
		if (rtype(ins->to) == RTmp && ins->to.val < Tmp0)
			push(ins->op, ins->cls, ins->to, ins->arg[0], ins->arg[1]);
	v = slpemit(fn, s, vals, n, kind);
	addr = base0;
	if (o0) {
		addr = newtmp("vec", Kl, fn);
		push(Oadd, Kl, addr, base0, getcon(o0, fn));
	}
	push(Ovecstore, Kw, R, v, addr);
	nvb = nib;
	vb = vnew(nvb, sizeof vb[0], PFn);
	memcpy(vb, ib, nvb * sizeof ib[0]);
	bv->ins = vnew(0, sizeof bv->ins[0], PFn);
	vgrow(&bv->ins, nvb);
	memmove(bv->ins, vb, nvb * sizeof vb[0]);
	bv->nins = nvb;
	bv->jmp.type = ojt;
	bv->jmp.arg = ojarg;
	bv->s1 = s1;
	bv->s2 = s2;

	/* b: the bases, then the test of every cross-base load region against the store's region */
	nib = 0;
	for (ins=ocopy; ins<&ocopy[norig]; ins++)
		if (rtype(ins->to) == RTmp && slpisbase(s, base0, ins->to.val))
			push(ins->op, ins->cls, ins->to, ins->arg[0], ins->arg[1]);
	for (k=0; k<s->nld; k++) {
		Ref la = base0, lb = s->lbase[k], ha, hb, c1, c2, c;

		if (req(lb, base0))
			continue;	/* the same base, the store's own region: in place, checked by the caller */
		if (o0) {
			la = newtmp("vec", Kl, fn);
			push(Oadd, Kl, la, base0, getcon(o0, fn));
		}
		if (s->loff[k]) {
			Ref t = newtmp("vec", Kl, fn);
			push(Oadd, Kl, t, s->lbase[k], getcon(s->loff[k], fn));
			lb = t;
		}
		ha = newtmp("vec", Kl, fn);
		push(Oadd, Kl, ha, la, getcon((int64_t)n * size, fn));
		hb = newtmp("vec", Kl, fn);
		push(Oadd, Kl, hb, lb, getcon((int64_t)n * s->lsz[k], fn));
		c1 = newtmp("vec", Kw, fn);
		push(Ocultl, Kw, c1, lb, ha);	/* the load starts before the store ends */
		c2 = newtmp("vec", Kw, fn);
		push(Ocultl, Kw, c2, la, hb);	/* the store starts before the load ends */
		c = newtmp("vec", Kw, fn);
		push(Oand, Kw, c, c1, c2);
		if (req(ov, R))
			ov = c;
		else {
			Ref t = newtmp("vec", Kw, fn);
			push(Oor, Kw, t, ov, c);
			ov = t;
		}
	}
	vgrow(&b->ins, nib);
	memmove(b->ins, ib, nib * sizeof ib[0]);
	b->nins = nib;
	b->jmp.type = Jjnz;
	b->jmp.arg = ov;
	b->s1 = bs;
	b->s2 = bv;

	/* bs: the original instructions, without the bases (they are in b) */
	bs->ins = vnew(0, sizeof bs->ins[0], PFn);
	for (ins=ocopy; ins<&ocopy[norig]; ins++)
		if (!(rtype(ins->to) == RTmp && slpisbase(s, base0, ins->to.val))) {
			vgrow(&bs->ins, bs->nins+1);
			bs->ins[bs->nins++] = *ins;
		}
	bs->jmp.type = ojt;
	bs->jmp.arg = ojarg;
	bs->s1 = s1;
	bs->s2 = s2;

	/* the successors: their phis take bs and bv as the predecessors that b was */
	if (s1)
		slpphi(s1, b, bs, bv);
	if (s2 && s2 != s1)
		slpphi(s2, b, bs, bv);

	/* the block order: b, bs, bv */
	bv->link = b->link;
	bs->link = bv;
	b->link = bs;
}

/* a block: SLP its one group of VF stores, if there is one */
/* Shared scratch of slpblock: slpdef[t] is the definition of temporary t in the block being scanned. The entries a block sets
   (slpset) are cleared when it is done, so a block costs its own size, not fn->ntmp. vecmut counts the blocks that were
   rewritten: the use counts are stale after one, and only then are they recomputed. */
static Ins **slpdef;
static uint slpdefn;
static uint *slpset;
static uint nslpset, capslpset;
static uint vecmut;

static void
vgrowu(uint **a, uint *cap, uint n)
{
	if (n > *cap) {
		*cap = *cap ? 2 * *cap : 64;
		if (*cap < n)
			*cap = n;
		*a = realloc(*a, *cap * sizeof *a[0]);
		if (!*a)
			die("vgrowu, out of memory");
	}
}

static void
slpdone(Slp *s)
{
	uint i;

	for (i=0; i<nslpset; i++)
		s->def[slpset[i]] = 0;
	nslpset = 0;
}

static int
slpblock(Fn *fn, Blk *b)
{
	Slp s;
	Ins *ins, *st[SLPN], *sj, *bd;
	Ref vals[8], base0, bj;
	int64_t o0, oj;
	int nst, kind, size, n, i, j, k, inplace, nkind;

	memset(&s, 0, sizeof s);
	s.b = b;
	if (slpdefn < fn->ntmp) {
		slpdef = realloc(slpdef, fn->ntmp * sizeof slpdef[0]);
		if (!slpdef)
			die("slpblock, out of memory");
		memset(slpdef + slpdefn, 0, (fn->ntmp - slpdefn) * sizeof slpdef[0]);
		slpdefn = fn->ntmp;
	}
	s.def = slpdef;
	nslpset = 0;
	for (ins=b->ins; ins<&b->ins[b->nins]; ins++)
		if (rtype(ins->to) == RTmp) {
			s.def[ins->to.val] = ins;
			vgrowu(&slpset, &capslpset, nslpset + 1);
			slpset[nslpset++] = ins->to.val;
		}
	if (!slpsimple(fn, b))
		goto no;
	nst = 0;
	for (ins=b->ins; ins<&b->ins[b->nins]; ins++)
		if (ins->op == Ostorew || ins->op == Ostores || ins->op == Ostored) {
			if (nst == SLPN)
				goto no;	/* more stores than st holds: not a block of one group (it overflowed st before) */
			st[nst++] = ins;
		}
	for (kind=LW; kind<=LD; kind++) {
		n = kind == LD ? 2 : 4;
		size = kind == LD ? 8 : 4;
		nkind = 0;
		for (i=0; i<nst; i++)
			if ((st[i]->op == Ostorew ? LW : st[i]->op == Ostores ? LS : LD) == kind)
				nkind++;
		if (nkind < n)
			continue;
		for (i=0; i<nst; i++) {
			int lk = st[i]->op == Ostorew ? LW : st[i]->op == Ostores ? LS : LD;

			if (lk != kind)
				continue;
			base0 = slpaddr(fn, &s, st[i]->arg[1], &o0);
			/* the base may be defined here by a copy of a value from outside (the ABI's): that copy is kept */
			bd = 0;
			if (!slpbase(&s, base0))
				continue;
			if (rtype(base0) == RTmp && s.def[base0.val])
				bd = s.def[base0.val];
			/* the stores of the group: at o0 + j*size, one each */
			for (j=0; j<n; j++) {
				sj = 0;
				for (k=0; k<nst; k++) {
					int ck = st[k]->op == Ostorew ? LW : st[k]->op == Ostores ? LS : LD;

					if (ck != kind)
						continue;
					bj = slpaddr(fn, &s, st[k]->arg[1], &oj);
					if (req(bj, base0) && oj == o0 + j*size) {
						sj = st[k];
						break;
					}
				}
				if (!sj)
					break;
				vals[j] = sj->arg[0];
			}
			if (j < n)
				continue;
			/* the tree of the values; the block has no other stores or loads than the tree's */
			s.nodes = 0;
			s.nld = 0;
			if (!slpok(fn, &s, vals, n, kind, 0))
				continue;
			{
				int nmem = 0;
				for (ins=b->ins; ins<&b->ins[b->nins]; ins++) {
					if (ins->op == Ostorew || ins->op == Ostores || ins->op == Ostored || ins->op == Oloadsw || ins->op == Oload)
						nmem++;
				}
				if (nmem != n + n * s.nld)
					continue;
			}
			/* the group's stores must be the block's, and its loads the tree's: the sizes already agree.
			 * Overlap: a load region other than the store's own must be in another base, or be tested. */
			inplace = 1;
			for (k=0; k<s.nld; k++) {
				if (req(s.lbase[k], base0) && s.loff[k] == o0 && s.lsz[k] == size)
					continue;
				if (req(s.lbase[k], base0))
					goto no;	/* the same base at another region: overlap is not tested */
				inplace = 0;
			}
			if (!inplace) {
				/* the run-time test: a block with phis is not split (its entries would move) */
				if (b->phi)
					goto no;
				slpsplit(fn, &s, b, vals, n, kind, size, base0, o0);
				if (vecremarks)
					fprintf(stderr, "vec: %s: block @%s: SLP with a run-time overlap test, %d stores\n",
						fn->name, b->name, n);
				slpdone(&s);
				vecmut++;
				return 1;
			}
			/* the block becomes the tree: its values' addresses are rebuilt, its instructions replaced */
			nib = 0;
			if (bd)
				push(bd->op, bd->cls, bd->to, bd->arg[0], bd->arg[1]);
			/* the copies into fixed registers (the return value) are kept, as the block's last effects */
			for (ins=b->ins; ins<&b->ins[b->nins]; ins++)
				if (rtype(ins->to) == RTmp && ins->to.val < Tmp0) {
					if (ins->op != Ocopy || (rtype(ins->arg[0]) == RTmp && s.def[ins->arg[0].val]))
						goto no;
					push(ins->op, ins->cls, ins->to, ins->arg[0], ins->arg[1]);
				}
			{
				Ref v = slpemit(fn, &s, vals, n, kind);
				Ref addr = base0;
				if (o0) {
					addr = newtmp("vec", Kl, fn);
					push(Oadd, Kl, addr, base0, getcon(o0, fn));
				}
				push(Ovecstore, Kw, R, v, addr);
			}
			vgrow(&b->ins, nib);
			memmove(b->ins, ib, nib * sizeof ib[0]);
			b->nins = nib;
			if (vecremarks)
				fprintf(stderr, "vec: %s: block @%s: SLP, %d stores of %d lanes vectorized\n",
					fn->name, b->name, n, kind == LD ? 2 : 4);
			slpdone(&s);
			vecmut++;
			return 1;
		}
	}
no:
	slpdone(&s);
	return 0;
}

/* ---- the check of the vector loops (nfcxx; docs/vectorize.md, "The check") ----
 *
 * After a loop is built, the vector loop is checked on its own, from the instructions just
 * emitted and not from findloop's tables, after PolCert's validators (arXiv 2612.08368): a
 * vector loop runs the iterations iv .. iv+VF-1 of the scalar loop one instruction at a time,
 * all lanes at once, so it is right when no two accesses of one iteration block that conflict
 * (one stores, and their bytes meet) run in the opposite order to the scalar loop's.
 *
 * Each address of the body is evaluated as base + c*iv + k (base a temporary defined outside the
 * loop, or none). For a counted loop (iv of class w, step VF) and an access of w bytes with
 * c*VF = w, lane j is element iv+j. Two such accesses X before Y of one base and step meet at
 * the scalar iterations i (X) and i' (Y) when c*(i - i') = kY - kX; the vector loop runs X(i)
 * before Y(i'), so the scalar loop must too: with d = (kY - kX)/c, 1 <= d <= VF-1 is a broken
 * dependence. That is an error (the compilation stops: a wrong program is worse than none).
 * Anything the check cannot decide (a pointer induction, a strided window, accesses whose bytes
 * meet without lining up, two steps for one base, a call) leaves the loop unverified: counted,
 * and named with -R. Accesses that do not move with iv are the vectorizer's own scratch (the iota
 * buffer) and are skipped. The runtime overlap test between bases is not checked here. */

static int vecchecked, vecunverified;	/* loops checked, and left unverified (for a debugger) */

typedef struct { int ok; Ref base; int64_t c, k; } Aff;

static Ins *
chkdef(Blk *h, Blk *b, Ref r)
{
	Blk *bb[2];
	uint n, j;

	bb[0] = h;
	bb[1] = b;
	for (n=0; n<2; n++)
		for (j=0; j<bb[n]->nins; j++)
			if (req(bb[n]->ins[j].to, r))
				return &bb[n]->ins[j];
	return 0;
}

static Aff
chkaff(Fn *fn, Blk *h, Blk *b, Ref iv, Ref r, int depth)
{
	Aff a = {0, R, 0, 0}, x, y;
	Ins *i;
	Phi *p;
	int64_t v;

	if (depth > 32)
		return a;
	if (req(r, iv)) {
		a.ok = 1;
		a.c = 1;
		return a;
	}
	if (conint(fn, r, &v)) {
		a.ok = 1;
		a.k = v;
		return a;
	}
	if (rtype(r) != RTmp)
		return a;
	for (p=h->phi; p; p=p->link)
		if (req(p->to, r))
			return a;	/* another phi of the header: a reduction, not an address */
	i = chkdef(h, b, r);
	if (!i) {
		a.ok = 1;	/* defined outside the loop: a base */
		a.base = r;
		return a;
	}
	switch (i->op) {
	case Ocopy:
	case Oextsw:
	case Oextuw:
		return chkaff(fn, h, b, iv, i->arg[0], depth+1);
	case Oadd:
	case Osub:
		x = chkaff(fn, h, b, iv, i->arg[0], depth+1);
		y = chkaff(fn, h, b, iv, i->arg[1], depth+1);
		if (!x.ok || !y.ok || !req(y.base, R) || (i->op == Oadd && !req(x.base, R) && !req(y.base, R)))
			return a;
		a.ok = 1;
		a.base = x.base;
		a.c = i->op == Oadd ? x.c + y.c : x.c - y.c;
		a.k = i->op == Oadd ? x.k + y.k : x.k - y.k;
		if (i->op == Oadd && req(x.base, R))
			a.base = y.base;
		return a;
	case Omul:
	case Oshl:
		x = chkaff(fn, h, b, iv, i->arg[0], depth+1);
		y = chkaff(fn, h, b, iv, i->arg[1], depth+1);
		if (i->op == Omul && x.ok && x.c == 0 && req(x.base, R)) {
			Aff t = x; x = y; y = t;
		}
		if (!x.ok || !y.ok || !req(x.base, R) || !req(y.base, R) || y.c != 0)
			return a;
		if (i->op == Oshl) {
			if (y.k < 0 || y.k > 32)
				return a;
			y.k = (int64_t)1 << y.k;
		}
		a.ok = 1;
		a.c = x.c * y.k;
		a.k = x.k * y.k;
		return a;
	default:
		return a;
	}
}

/* the bytes an instruction reads or writes, its address, and whether it stores; 0 if it is not a memory access */
static int
chkmem(Ins *i, Ref *adr, int *st)
{
	*st = 0;
	switch (i->op) {
	case Ovecload: *adr = i->arg[0]; return 16;
	case Ovecload256: *adr = i->arg[0]; return 32;
	case Ovecload8: *adr = i->arg[0]; return 8;
	case Ovecstore: *st = 1; *adr = i->arg[1]; return 16;
	case Ovecstore256: *st = 1; *adr = i->arg[1]; return 32;
	case Ovecstore8: *st = 1; *adr = i->arg[1]; return 8;
	case Oloadsb: case Oloadub: *adr = i->arg[0]; return 1;
	case Oloadsh: case Oloaduh: *adr = i->arg[0]; return 2;
	case Oloadsw: case Oloaduw: *adr = i->arg[0]; return 4;
	case Oload: *adr = i->arg[0]; return KWIDE(i->cls) ? 8 : 4;
	case Ostoreb: *st = 1; *adr = i->arg[1]; return 1;
	case Ostoreh: *st = 1; *adr = i->arg[1]; return 2;
	case Ostorew: case Ostores: *st = 1; *adr = i->arg[1]; return 4;
	case Ostorel: case Ostored: *st = 1; *adr = i->arg[1]; return 8;
	}
	return 0;
}

static int
chkfail(Fn *fn, Blk *h, char *why)
{
	vecunverified++;
	if (vecremarks || debug['V'])
		fprintf(stderr, "vec: %s: check: vector loop at @%u unverified: %s\n", fn->name, h->id, why);
	return 0;
}

/* check the vector loop with header h and body b (one block, jumping back to h) */
static int
chkloop(Fn *fn, Blk *h, Blk *b)
{
	enum { NA = 64 };
	struct { Aff a; int w, st; } ac[NA];
	Phi *p;
	Ins *i;
	Ref iv, adr;
	int64_t vf, av, d;
	int n, x, y, w, st, ptr;
	uint j;

	iv = R;
	vf = 0;
	for (p=h->phi; p; p=p->link)
		for (j=0; j<p->narg; j++) {
			if (p->blk[j] != b || rtype(p->arg[j]) != RTmp)
				continue;
			i = chkdef(h, b, p->arg[j]);
			if (i && (i->op == Oadd || i->op == Osub) && req(i->arg[0], p->to) && conint(fn, i->arg[1], &d) && d != 0) {
				iv = p->to;
				vf = i->op == Oadd ? d : -d;
			}
		}
	if (req(iv, R))
		return chkfail(fn, h, "no induction");
	ptr = fn->tmp[iv.val].cls == Kl;
	n = 0;
	for (i=b->ins; i<&b->ins[b->nins]; i++) {
		if (i->op == Ocall || isarg(i->op) || i->op == Oblit0 || i->op == Oblit1 || (i->op >= Ovecloadst && i->op <= Ovecstorestd))
			return chkfail(fn, h, "a call, a blit or a strided vector access");
		if (!(w = chkmem(i, &adr, &st)))
			continue;
		if (n == NA)
			return chkfail(fn, h, "too many accesses");
		ac[n].a = chkaff(fn, h, b, iv, adr, 0);
		if (!ac[n].a.ok)
			return chkfail(fn, h, "an address that is not affine in the induction");
		ac[n].w = w;
		ac[n].st = st;
		if (ac[n].a.c != 0)
			n++;	/* else the vectorizer's scratch (the iota buffer) */
	}
	for (x=0; x<n; x++)
		for (y=x+1; y<n; y++) {
			Aff *ax = &ac[x].a, *ay = &ac[y].a;
			int64_t lo, hi;

			if (!ac[x].st && !ac[y].st)
				continue;
			if (!req(ax->base, ay->base))
				continue;	/* two arrays: the runtime overlap test's business */
			if (ax->c != ay->c)
				return chkfail(fn, h, "one base with two steps");
			lo = ax->k > ay->k ? ax->k : ay->k;
			hi = ax->k + ac[x].w < ay->k + ac[y].w ? ax->k + ac[x].w : ay->k + ac[y].w;
			if (ax->k == ay->k && ac[x].w == ac[y].w)
				continue;	/* the same lanes: iteration by iteration, as the scalar loop */
			av = vf < 0 ? -vf : vf;
			if (ptr || ac[x].w != ac[y].w || (ax->c * vf != ac[x].w && ax->c * vf != -ac[x].w)) {
				/* the lanes are not elements iv .. iv+VF-1 (or the element size is not known, with a pointer
				 * induction): sure only when the two never meet within one block of iterations */
				d = ax->k > ay->k ? ax->k - ay->k : ay->k - ax->k;
				if (lo < hi || d < (ax->c < 0 ? -ax->c : ax->c) * av + ac[x].w)
					return chkfail(fn, h, "accesses of one base close enough to meet, with lanes that are not known elements");
				continue;
			}
			if ((ay->k - ax->k) % ax->c != 0) {
				if (lo < hi)
					return chkfail(fn, h, "accesses of one base that meet without lining up");
				continue;
			}
			/* X(i) and Y(i') meet when i - i' = d; Y(i') comes first in the scalar loop when i' is the earlier
			 * iteration: i' < i counting up, i' > i counting down */
			d = (ay->k - ax->k) / ax->c * (vf < 0 ? -1 : 1);
			if (d >= 1 && d <= av - 1)
				die("vec: %s: the vector loop at @%u breaks a dependence: an access at offset %lld runs before "
				    "one at offset %lld, %lld iteration(s) earlier in the scalar loop (vec.c, chkloop)",
				    fn->name, h->id, (long long)ax->k, (long long)ay->k, (long long)d);
		}
	vecchecked++;
	if (vecremarks || debug['V'])
		fprintf(stderr, "vec: %s: check: vector loop at @%u verified: %d accesses, step %lld%s\n",
			fn->name, h->id, n, (long long)vf, ptr ? " bytes (pointer)" : "");
	return 1;
}

/* every vector loop of fn: a block with a vector access that is both a successor and the latch of a header */
static void
vecchk(Fn *fn)
{
	Blk *b, *h;
	Phi *p;
	Ref adr;
	int st;
	uint j, k;

	for (b=fn->start; b; b=b->link) {
		for (j=0; j<b->nins; j++)
			if (chkmem(&b->ins[j], &adr, &st) && (b->ins[j].op >= Ovecload && b->ins[j].op <= Ovecstore))
				break;
		if (j == b->nins) {
			for (j=0; j<b->nins; j++)
				if (b->ins[j].op == Ovecload256 || b->ins[j].op == Ovecstore256
				 || b->ins[j].op == Ovecload8 || b->ins[j].op == Ovecstore8)
					break;
			if (j == b->nins)
				continue;
		}
		h = b->s1;
		if (b->jmp.type != Jjmp || !h || (h->s1 != b && h->s2 != b))
			continue;	/* straight-line vector code (the iota of a preheader) */
		for (p=h->phi; p; p=p->link) {
			for (k=0; k<p->narg; k++)
				if (p->blk[k] == b)
					break;
			if (k < p->narg)
				break;
		}
		if (p)
			chkloop(fn, h, b);
	}
}

void
vec(Fn *fn)
{
	Blk **cand, *b;
	uint n, nc, k;
	Loop lp;

	int rvv = strcmp(T.name, "rv64") == 0;

	if (nofp || (rvv ? !vecavx : (strcmp(T.name, "amd64_sysv") != 0 && strcmp(T.name, "arm64") != 0)))
		return;
	ib = vnew(0, sizeof ib[0], PHeap);
	pib = vnew(0, sizeof pib[0], PHeap);
	nib = 0;
	vbufset = 0;
	/* the candidates first: a loop changed by an earlier one is not in the list */
	cand = vnew(0, sizeof cand[0], PFn);
	nc = 0;
	for (n=0; n<fn->nblk; n++) {
		b = fn->rpo[n];
		if (b->jmp.type == Jjnz) {
			vgrow(&cand, nc+1);
			cand[nc++] = b;
		}
	}
	filluse(fn);
	for (k=0; k<nc; k++) {
		memset(&lp, 0, sizeof lp);
		if (debug['W'])
			printfn(fn, stderr);	/* -d W: the IR the pass sees */
		vecfn = fn;
		if (findloop(fn, cand[k], &lp)) {
			if (debug['V'] || vecremarks)
				fprintf(stderr, "vec: %s: loop at @%d vectorized: %d lanes, %d bases, %d reductions%s%s\n",
					fn->name, cand[k]->id, lp.vf, lp.nbref, lp.nred,
					lp.ptr ? ", pointer" : "", lp.hascond ? ", if" : "");
			vecw = lp.wide;
			vecr = lp.rvv;
			build(fn, &lp);
			vecw = vecr = 0;
			fillcfg(fn);
			filluse(fn);
			if (debug['V'])
				printfn(fn, stderr);	/* (ssacheck does not apply here: the ABI has made register copies) */
		}
		free(lp.inl);
		free(lp.dch);
		free(lp.idx);
		free(lp.adr);
		free(lp.strd);
		free(lp.lane);
		free(lp.step);
		free(lp.ioff);
		free(lp.base);
		free(lp.inb);
		free(lp.map);
		free(lp.redof);
	}
	if (!rvv)
		vecchk(fn);
	/* straight-line code, block by block (SLP; not on rv64 yet) */
	if (!rvv) {
		uint seen = vecmut;
		filluse(fn);
		for (n=0; n<fn->nblk; n++) {
			if (vecmut != seen) {
				filluse(fn);
				seen = vecmut;
			}
			slpblock(fn, fn->rpo[n]);
			if (debug['W'])
				printfn(fn, stderr);	/* -d W: the IR after the SLP rewrite */
		}
	}
	free(slpdef);
	slpdef = 0;
	slpdefn = 0;
	free(slpset);
	slpset = 0;
	nslpset = capslpset = 0;
	vfree(ib);
	ib = 0;
	vfree(pib);
	pib = 0;
}
