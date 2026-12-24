#include "all.h"

void
liveon(BSet *v, Blk *b, Blk *s)
{
	Phi *p;
	uint a;

	bscopy(v, s->in);
	for (p=s->phi; p; p=p->link)
		if (rtype(p->to) == RTmp)
			bsclr(v, p->to.val);
	for (p=s->phi; p; p=p->link)
		for (a=0; a<p->narg; a++)
			if (p->blk[a] == b)
			if (rtype(p->arg[a]) == RTmp) {
				bsset(v, p->arg[a].val);
				bsset(b->gen, p->arg[a].val);
			}
}

/* a block that makes a call: an unwinder can leave the call for the function's landing pad (fn->eh_lp), so the values the
   pad uses are live across the call (in callee-saved registers or spilled, as with any value live across a call) */
static int
blkhascall(Blk *b)
{
	Ins *i;

	for (i=b->ins; i!=&b->ins[b->nins]; i++)
		if (i->op == Ocall)
			return 1;
	return 0;
}

static void
bset(Ref r, Blk *b, int *nlv, Tmp *tmp)
{

	if (rtype(r) != RTmp)
		return;
	bsset(b->gen, r.val);
	if (!bshas(b->in, r.val)) {
		nlv[KBASE(tmp[r.val].cls)]++;
		bsset(b->in, r.val);
	}
}

/* liveness analysis
 * requires rpo computation
 */
void
filllive(Fn *f)
{
	Blk *b;
	Ins *i;
	int k, t, m[2], n, chg, first, nlv[2];
	BSet u[1], v[1], fp[1];
	Mem *ma;

	bsinit(u, f->ntmp);
	bsinit(v, f->ntmp);
	bsinit(fp, f->ntmp); /* the temporaries in floating-point registers */
	for (t=0; t<f->ntmp; t++)
		if (KBASE(f->tmp[t].cls) == 1)
			bsset(fp, t);
	for (b=f->start; b; b=b->link) {
		bsinit(b->in, f->ntmp);
		bsinit(b->out, f->ntmp);
		bsinit(b->gen, f->ntmp);
	}
	first = 1;
Again:
	chg = 0;
	for (n=f->nblk-1; n>=0; n--) {
		b = f->rpo[n];

		bscopy(u, b->out);
		if (b->s1) {
			liveon(v, b, b->s1);
			bsunion(b->out, v);
		}
		if (b->s2) {
			liveon(v, b, b->s2);
			bsunion(b->out, v);
		}
		for (uint k=2; k<nsuccslot(b); k++) {
			liveon(v, b, *succslot(b, k));
			bsunion(b->out, v);
		}
		if (f->eh_lp && b != f->eh_lp && blkhascall(b)) {
			liveon(v, b, f->eh_lp);
			bsunion(b->out, v);
		}
		/* exception tables: a call of b can leave for the landing pad b->ehlp */
		if (b->ehmode == EhPad && blkhascall(b)) {
			liveon(v, b, b->ehlp);
			/* the registers the pad reads first (ehptr, ehsel) are the unwinder's, not live across the calls */
			v->t[0] &= T.rglob;
			bsunion(b->out, v);
		}
		/* the rest depends only on what is live out */
		if (!first && bsequal(b->out, u))
			continue;
		chg = 1;

		b->out->t[0] |= T.rglob;
		bscopy(b->in, b->out);
		bscopy(v, b->in);
		nlv[0] = bscount(v);
		bsinter(v, fp);
		nlv[1] = bscount(v);
		nlv[0] -= nlv[1];
		if (rtype(b->jmp.arg) == RCall) {
			/* a returning block with a call that unwinds to a
			 * landing pad also has the pad's values live out */
			assert(b->ehmode == EhPad || f->eh_lp
				|| ((int)bscount(b->in) == T.nrglob &&
				b->in->t[0] == T.rglob));
			b->in->t[0] |= T.retregs(b->jmp.arg, nlv);
		} else
			bset(b->jmp.arg, b, nlv, f->tmp);
		for (k=0; k<2; k++)
			b->nlive[k] = nlv[k];
		for (i=&b->ins[b->nins]; i!=b->ins;) {
			if ((--i)->op == Ocall && rtype(i->arg[1]) == RCall) {
				b->in->t[0] &= ~T.retregs(i->arg[1], m);
				for (k=0; k<2; k++) {
					nlv[k] -= m[k];
					/* caller-save registers are used
					 * by the callee, in that sense,
					 * right in the middle of the call,
					 * they are live: */
					nlv[k] += T.nrsave[k];
					if (nlv[k] > b->nlive[k])
						b->nlive[k] = nlv[k];
				}
				b->in->t[0] |= T.argregs(i->arg[1], m);
				for (k=0; k<2; k++) {
					nlv[k] -= T.nrsave[k];
					nlv[k] += m[k];
				}
			}
			if (!req(i->to, R)) {
				assert(rtype(i->to) == RTmp);
				t = i->to.val;
				if (bshas(b->in, t))
					nlv[KBASE(f->tmp[t].cls)]--;
				bsset(b->gen, t);
				bsclr(b->in, t);
			}
			for (k=0; k<2; k++)
				switch (rtype(i->arg[k])) {
				case RMem:
					ma = &f->mem[i->arg[k].val];
					bset(ma->base, b, nlv, f->tmp);
					bset(ma->index, b, nlv, f->tmp);
					break;
				default:
					bset(i->arg[k], b, nlv, f->tmp);
					break;
				}
			for (k=0; k<2; k++)
				if (nlv[k] > b->nlive[k])
					b->nlive[k] = nlv[k];
		}
	}
	first = 0;
	if (chg)
		goto Again;

	if (debug['L']) {
		fprintf(stderr, "\n> Liveness analysis:\n");
		for (b=f->start; b; b=b->link) {
			fprintf(stderr, "\t%-10sin:   ", b->name);
			dumpts(b->in, f->tmp, stderr);
			fprintf(stderr, "\t          out:  ");
			dumpts(b->out, f->tmp, stderr);
			fprintf(stderr, "\t          gen:  ");
			dumpts(b->gen, f->tmp, stderr);
			fprintf(stderr, "\t          live: ");
			fprintf(stderr, "%d %d\n", b->nlive[0], b->nlive[1]);
		}
	}
}
