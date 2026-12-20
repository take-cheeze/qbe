#include "all.h"

/* C-SKY ABI v2 assembly for gas
 *
 *      r8 + fsz + 4*nsave + 16   stack arguments (variadic)
 *      r8 + fsz + 4*nsave        r0-r3, of a variadic function;
 *                                else the stack arguments
 *      r8 + fsz                  r15, r8, the callee-saves
 *      r8                        locals and spills
 *
 * r13 is the scratch register.  The C bit holds the result of
 * the last comparison: a jnz on it right after does not test
 * the register again.
 */

typedef struct E E;

struct E {
	FILE *f;
	Fn *fn;
	uint64_t fsz;
	uint64_t argoff; /* r8 to argument word -4 or 0 */
	/* what the frame is addressed from: sp while nothing moves
	 * it (16-bit loads and stores), else r8 */
	char *fp;
	int nsave;
	int needfp;
	uint64_t save; /* from r8: the callee-saved registers, for
	                * setjmp and unwind_init */
};

#define SCRATCH "r13"

static char *rname[] = {
	[R0] = "r0", [R1] = "r1", [R2] = "r2", [R3] = "r3",
	[R4] = "r4", [R5] = "r5", [R6] = "r6", [R7] = "r7",
	[R8] = "r8", [R9] = "r9", [R10] = "r10", [R11] = "r11",
	[R12] = "r12", [SP] = "sp",
};

static char *
reg(Ref r)
{
	assert(rtype(r) == RTmp && isreg(r));
	return rname[r.val];
}

static Con *
con(Ref r, E *e)
{
	assert(rtype(r) == RCon);
	return &e->fn->con[r.val];
}

static int32_t
ival(Ref r, E *e)
{
	Con *c;

	c = con(r, e);
	if (c->type == CUndef)
		return 0;
	assert(c->type == CBits);
	return c->bits.i;
}

static void
movi(char *to, uint32_t v, E *e)
{
	if (v <= 0xffff)
		fprintf(e->f, "\tmovi %s, %u\n", to, v);
	else if (!(v & 0xffff))
		fprintf(e->f, "\tmovih %s, %u\n", to, v >> 16);
	else	/* a literal: 6 bytes against 8, and shared */
		fprintf(e->f, "\tlrw %s, %u\n", to, v);
}

static void
loadcon(char *to, Ref r, E *e)
{
	Con *c;
	char *l, *p;

	c = con(r, e);
	switch (c->type) {
	case CUndef:
	case CBits:
		movi(to, ival(r, e), e);
		break;
	case CAddr:
		assert(c->sym.type == SGlo);
		l = str(c->sym.id);
		p = l[0] == '"' ? "" : T.assym;
		fprintf(e->f, "\tlrw %s, %s%s", to, p, l);
		if ((int32_t)c->bits.i)
			fprintf(e->f, "%+"PRId32, (int32_t)c->bits.i);
		fputc('\n', e->f);
		break;
	}
}

/* to = from + v */
static void
addimm(char *to, char *from, int64_t v, E *e)
{
	if (v == 0) {
		if (strcmp(to, from) != 0)
			fprintf(e->f, "\tmov %s, %s\n", to, from);
	} else if (v > 0 && v <= 4096)
		fprintf(e->f, "\taddi %s, %s, %"PRId64"\n", to, from, v);
	else if (v < 0 && v >= -4096)
		fprintf(e->f, "\tsubi %s, %s, %"PRId64"\n", to, from, -v);
	else {
		movi(SCRATCH, v, e);
		fprintf(e->f, "\taddu %s, %s, "SCRATCH"\n", to, from);
	}
}

static uint64_t
slotoff(Ref r, E *e)
{
	int s;

	s = rsval(r);
	if (s >= 0) {
		assert(s < e->fn->slot);
		return 4 * (uint64_t)s;
	}
	assert(s <= -2);
	return e->argoff + 4 * (SLOTARG(s) + (e->fn->vararg ? 4 : 0));
}

/* a load or store of size sz at the address a: a register
 * or a slot */
static void
mem(char *op, char *r, Ref a, int sz, E *e)
{
	uint64_t off;
	Mem *m;

	if (rtype(a) == RSlot) {
		off = slotoff(a, e);
		if (off <= 4095u * sz && off % sz == 0)
			fprintf(e->f, "\t%s %s, (%s, %"PRIu64")\n",
				op, r, e->fp, off);
		else {
			movi(SCRATCH, off, e);
			fprintf(e->f, "\taddu "SCRATCH", "SCRATCH", %s\n",
				e->fp);
			fprintf(e->f, "\t%s %s, ("SCRATCH", 0)\n", op, r);
		}
	} else if (rtype(a) == RMem) {
		m = &e->fn->mem[a.val];
		assert(rtype(m->base) == RTmp);
		if (!req(m->index, R)) {
			/* ld.w -> ldr.w, st.b -> str.b */
			fprintf(e->f, "\t%.2sr%s %s, (%s, %s << %d)\n",
				op, op + 2, r,
				m->base.val == R8 ? e->fp : reg(m->base),
				reg(m->index), m->scale == 8 ? 3
				: m->scale == 4 ? 2 : m->scale == 2 ? 1 : 0);
			return;
		}
		fprintf(e->f, "\t%s %s, (%s, %"PRId64")\n", op, r,
			m->base.val == R8 ? e->fp : reg(m->base),
			m->offset.bits.i);
	} else
		fprintf(e->f, "\t%s %s, (%s, 0)\n", op, r, reg(a));
}

/* writes the comparison: returns 1 when C is its result, 0
 * when C is its negation */
static int
cmp(Ins *i, int c, E *e)
{
	static struct { char *op; int swap, pos; } t[] = {
		[Cieq]  = {"cmpne", 0, 0},
		[Cine]  = {"cmpne", 0, 1},
		[Cisge] = {"cmplt", 0, 0},
		[Cisgt] = {"cmplt", 1, 1},
		[Cisle] = {"cmplt", 1, 0},
		[Cislt] = {"cmplt", 0, 1},
		[Ciuge] = {"cmphs", 0, 1},
		[Ciugt] = {"cmphs", 1, 0},
		[Ciule] = {"cmphs", 1, 1},
		[Ciult] = {"cmphs", 0, 0},
	};
	char *a, *b;
	uint32_t v;

	if (rtype(i->arg[1]) == RCon) {
		v = ival(i->arg[1], e);
		if (c == Cieq || c == Cine) {
			fprintf(e->f, "\tcmpnei %s, %u\n", reg(i->arg[0]), v);
			return c == Cine;
		}
		/* x <= v is x < v+1; cmplti and cmphsi have the
		 * sense of slt and uge */
		if (c == Cisle || c == Cisgt || c == Ciule || c == Ciugt)
			v++;
		fprintf(e->f, "\t%s %s, %u\n",
			c >= Ciuge ? "cmphsi" : "cmplti", reg(i->arg[0]), v);
		switch (c) {
		case Cislt: case Cisle: case Ciuge: case Ciugt:
			return 1;
		}
		return 0;
	} else {
		a = reg(i->arg[t[c].swap]);
		b = reg(i->arg[!t[c].swap]);
		fprintf(e->f, "\t%s %s, %s\n", t[c].op, a, b);
	}
	return t[c].pos;
}

/* r4-r7 and r9-r11 to or from their area above the slots */
static void
saveregs(char *op, E *e)
{
	static int r[] = {4, 5, 6, 7, 9, 10, 11};
	char name[4];
	int k;

	for (k=0; k<7; k++) {
		snprintf(name, sizeof name, "r%d", r[k]);
		if (e->save + 4*k <= 16380)
			fprintf(e->f, "\t%s %s, (r8, %"PRIu64")\n",
				op, name, e->save + 4*k);
		else
			die("frame too large for setjmp");
	}
}

/* The FPU's operations: operands and result are in general
 * registers, moved through vr0 and vr1 (which the C code of
 * -mfloat-abi=softfp does not keep across calls either) */
static int
emitfpu(Ins *i, E *e)
{
	static struct { int op; char *insn; } ar[] = {
		{Oxfadd, "fadds"}, {Oxfsub, "fsubs"},
		{Oxfmul, "fmuls"}, {Oxfdiv, "fdivs"},
	};
	static struct { int op; char *insn, *mv; } cm[] = {
		{Oxfceq, "fcmpnes", "mvcv"}, {Oxfcne, "fcmpnes", "mvc"},
		{Oxfclt, "fcmplts", "mvc"}, {Oxfcge, "fcmphss", "mvc"},
		{Oxfco, "fcmpuos", "mvcv"}, {Oxfcuo, "fcmpuos", "mvc"},
	};
	static struct { int op; char *insn; } cv[] = {
		{Oxfstosi, "fstosi.rz"}, {Oxfstoui, "fstoui.rz"},
		{Oxfsitos, "fsitos"}, {Oxfuitos, "fuitos"},
	};
	int k;

	for (k=0; k<4; k++)
		if (i->op == ar[k].op) {
			fprintf(e->f, "\tfmtvrl vr0, %s\n\tfmtvrl vr1, %s\n",
				reg(i->arg[0]), reg(i->arg[1]));
			fprintf(e->f, "\t%s vr0, vr0, vr1\n", ar[k].insn);
			fprintf(e->f, "\tfmfvrl %s, vr0\n", reg(i->to));
			return 1;
		}
	for (k=0; k<6; k++)
		if (i->op == cm[k].op) {
			fprintf(e->f, "\tfmtvrl vr0, %s\n\tfmtvrl vr1, %s\n",
				reg(i->arg[0]), reg(i->arg[1]));
			fprintf(e->f, "\t%s vr0, vr1\n", cm[k].insn);
			fprintf(e->f, "\t%s %s\n", cm[k].mv, reg(i->to));
			return 1;
		}
	for (k=0; k<4; k++)
		if (i->op == cv[k].op) {
			fprintf(e->f, "\tfmtvrl vr0, %s\n", reg(i->arg[0]));
			fprintf(e->f, "\t%s vr0, vr0\n", cv[k].insn);
			fprintf(e->f, "\tfmfvrl %s, vr0\n", reg(i->to));
			return 1;
		}
	return 0;
}

static void
emitins(Ins *i, E *e)
{
	static char *op3[] = {
		[Oadd] = "addu", [Osub] = "subu", [Omul] = "mult",
		[Oand] = "and", [Oor] = "or", [Oxor] = "xor",
		[Odiv] = "divs", [Oudiv] = "divu",
		[Oshl] = "lsl", [Oshr] = "lsr", [Osar] = "asr",
	};
	static char *opi[] = {
		[Oand] = "andi", [Oor] = "ori", [Oxor] = "xori",
		[Oshl] = "lsli", [Oshr] = "lsri", [Osar] = "asri",
	};
	char *to, *a, *b;
	int32_t v;
	Con *c;

	if (i->cls != Kw && !isstore(i->op) && i->op != Ocall
	&& i->op != Onop && i->op != Odbgloc)
		die("class %c on csky (%s)", "wlsd"[i->cls], optab[i->op].name);
	if (emitfpu(i, e))
		return;
	switch (i->op) {
	case Onop:
		break;
	case Odbgloc:
		emitdbgloc(i->arg[0].val, i->arg[1].val, e->f);
		break;
	case Oadd:
	case Osub:
		to = reg(i->to);
		a = req(i->arg[0], TMP(R8)) ? e->fp : reg(i->arg[0]);
		if (rtype(i->arg[1]) == RCon) {
			v = ival(i->arg[1], e);
			addimm(to, a, i->op == Oadd ? v : -(int64_t)v, e);
			break;
		}
		goto Three;
	case Oshl:
	case Oshr:
	case Osar:
		to = reg(i->to);
		a = reg(i->arg[0]);
		if (rtype(i->arg[1]) == RCon) {
			v = ival(i->arg[1], e) & 31;
			if (v)
				fprintf(e->f, "\t%s %s, %s, %d\n",
					opi[i->op], to, a, v);
			else
				addimm(to, a, 0, e);
			break;
		}
		/* the hardware takes 6 bits of the amount */
		fprintf(e->f, "\tandi "SCRATCH", %s, 31\n", reg(i->arg[1]));
		fprintf(e->f, "\t%s %s, %s, "SCRATCH"\n", op3[i->op], to, a);
		break;
	case Oand:
	case Oor:
	case Oxor:
		to = reg(i->to);
		a = reg(i->arg[0]);
		if (rtype(i->arg[1]) == RCon) {
			v = ival(i->arg[1], e);
			if (i->op == Oand && (v < 0 || v > 4095))
				fprintf(e->f, "\tandni %s, %s, %d\n", to, a, ~v);
			else
				fprintf(e->f, "\t%s %s, %s, %d\n",
					opi[i->op], to, a, v);
			break;
		}
		goto Three;
	case Omul:
	case Odiv:
	case Oudiv:
		to = reg(i->to);
		a = reg(i->arg[0]);
	Three:
		fprintf(e->f, "\t%s %s, %s, %s\n",
			op3[i->op], to, a, reg(i->arg[1]));
		break;
	case Orem:
	case Ourem:
		to = reg(i->to);
		a = reg(i->arg[0]);
		b = reg(i->arg[1]);
		fprintf(e->f, "\t%s "SCRATCH", %s, %s\n",
			i->op == Orem ? "divs" : "divu", a, b);
		fprintf(e->f, "\tmult "SCRATCH", "SCRATCH", %s\n", b);
		fprintf(e->f, "\tsubu %s, %s, "SCRATCH"\n", to, a);
		break;
	case Oneg:
		fprintf(e->f, "\tmovi "SCRATCH", 0\n");
		fprintf(e->f, "\tsubu %s, "SCRATCH", %s\n",
			reg(i->to), reg(i->arg[0]));
		break;
	case Ostorew:
	case Ostoreh:
	case Ostoreb:
		mem(i->op == Ostorew ? "st.w" : i->op == Ostoreh ? "st.h" : "st.b",
			reg(i->arg[0]), i->arg[1],
			i->op == Ostorew ? 4 : i->op == Ostoreh ? 2 : 1, e);
		break;
	case Oload:
	case Oloadsw:
	case Oloaduw:
		mem("ld.w", reg(i->to), i->arg[0], 4, e);
		break;
	case Oloadsh:
		mem("ld.hs", reg(i->to), i->arg[0], 2, e);
		break;
	case Oloaduh:
		mem("ld.h", reg(i->to), i->arg[0], 2, e);
		break;
	case Oloadsb:
		mem("ld.bs", reg(i->to), i->arg[0], 1, e);
		break;
	case Oloadub:
		mem("ld.b", reg(i->to), i->arg[0], 1, e);
		break;
	case Oextsb:
	case Oextub:
	case Oextsh:
	case Oextuh:
		fprintf(e->f, "\t%s %s, %s\n",
			i->op == Oextsb ? "sextb" : i->op == Oextub ? "zextb"
			: i->op == Oextsh ? "sexth" : "zexth",
			reg(i->to), reg(i->arg[0]));
		break;
	case Oextsw:
	case Oextuw:
		addimm(reg(i->to), reg(i->arg[0]), 0, e);
		break;
	case Oaddr:
		assert(rtype(i->arg[0]) == RSlot);
		addimm(reg(i->to), e->fp, slotoff(i->arg[0], e), e);
		break;
	case Ocopy:
		if (req(i->to, R) || req(i->arg[0], R) || req(i->to, i->arg[0]))
			break;
		if (rtype(i->to) == RSlot) {
			switch (rtype(i->arg[0])) {
			case RSlot:
				mem("ld.w", SCRATCH, i->arg[0], 4, e);
				break;
			case RCon:
				loadcon(SCRATCH, i->arg[0], e);
				break;
			default:
				mem("st.w", reg(i->arg[0]), i->to, 4, e);
				return;
			}
			/* a far slot needs the scratch register for
			 * its address: go through the stack */
			if (slotoff(i->to, e) > 4095*4) {
				/* sp moves below: address from r8 */
				char *fp = e->fp;

				e->fp = "r8";
				fprintf(e->f, "\tsubi sp, sp, 4\n\tst.w r0, (sp, 0)\n");
				fprintf(e->f, "\tmov r0, "SCRATCH"\n");
				mem("st.w", "r0", i->to, 4, e);
				fprintf(e->f, "\tld.w r0, (sp, 0)\n\taddi sp, sp, 4\n");
				e->fp = fp;
			} else
				mem("st.w", SCRATCH, i->to, 4, e);
			break;
		}
		switch (rtype(i->arg[0])) {
		case RCon:
			loadcon(reg(i->to), i->arg[0], e);
			break;
		case RSlot:
			mem("ld.w", reg(i->to), i->arg[0], 4, e);
			break;
		default:
			fprintf(e->f, "\tmov %s, %s\n",
				reg(i->to), reg(i->arg[0]));
			break;
		}
		break;
	case Oswap:
		fprintf(e->f, "\tmov "SCRATCH", %s\n", reg(i->arg[0]));
		fprintf(e->f, "\tmov %s, %s\n", reg(i->arg[0]), reg(i->arg[1]));
		fprintf(e->f, "\tmov %s, "SCRATCH"\n", reg(i->arg[1]));
		break;
	case Ocall:
		if (rtype(i->arg[0]) == RCon) {
			c = con(i->arg[0], e);
			assert(c->type == CAddr);
			/* __builtin_return_address(0) and
			 * __builtin_frame_address(0), which only the
			 * function's own frame can answer: r15 is the
			 * last register push stored, and the frame
			 * address is sp as the function was entered */
			if (strcmp(str(c->sym.id), "__pathb_retaddr") == 0) {
				addimm("r0", e->fp,
					e->fsz + 4 * (e->nsave - 1), e);
				fputs("\tld.w r0, (r0, 0)\n", e->f);
				break;
			}
			/* __builtin_setjmp, __builtin_longjmp and
			 * __builtin_unwind_init, with gcc's buffer (frame
			 * pointer, resume address, sp), so that a frame of
			 * either compiler receives the other's longjmp */
			if (strcmp(str(c->sym.id), "__pathb_bsetjmp") == 0) {
				static int n;

				saveregs("st.w", e);
				fputs("\tst.w r8, (r0, 0)\n", e->f);
				fprintf(e->f, "\tlrw "SCRATCH", %ssj%d\n",
					T.asloc, n);
				fputs("\tst.w "SCRATCH", (r0, 4)\n"
					"\tst.w sp, (r0, 8)\n"
					"\tmovi r0, 0\n", e->f);
				fprintf(e->f, "\tjbr %ssj%de\n%ssj%d:\n",
					T.asloc, n, T.asloc, n);
				/* the registers as setjmp left them, as
				 * the code after the call expects */
				saveregs("ld.w", e);
				fprintf(e->f, "\tmovi r0, 1\n%ssj%de:\n",
					T.asloc, n);
				n++;
				break;
			}
			if (strcmp(str(c->sym.id), "__pathb_blongjmp") == 0) {
				fputs("\tld.w r8, (r0, 0)\n"
					"\tld.w "SCRATCH", (r0, 4)\n"
					"\tld.w sp, (r0, 8)\n"
					"\tjmp "SCRATCH"\n", e->f);
				break;
			}
			/* the callee-saved registers on the stack, for
			 * a collector that scans it */
			if (strcmp(str(c->sym.id), "__pathb_unwind_init") == 0) {
				saveregs("st.w", e);
				break;
			}
			if (strcmp(str(c->sym.id), "__pathb_frameaddr") == 0) {
				addimm("r0", e->fp, e->fsz + 4 * e->nsave
					+ (e->fn->vararg ? 16 : 0), e);
				break;
			}
			fprintf(e->f, "\tjbsr %s%s",
				str(c->sym.id)[0] == '"' ? "" : T.assym,
				str(c->sym.id));
			if ((int32_t)c->bits.i)
				fprintf(e->f, "%+"PRId32, (int32_t)c->bits.i);
			fputc('\n', e->f);
		} else
			fprintf(e->f, "\tjsr %s\n", reg(i->arg[0]));
		break;
	case Osalloc:
		if (rtype(i->arg[0]) == RCon)
			addimm("sp", "sp", -(int64_t)ival(i->arg[0], e), e);
		else
			fprintf(e->f, "\tsubu sp, sp, %s\n", reg(i->arg[0]));
		if (!req(i->to, R))
			fprintf(e->f, "\tmov %s, sp\n", reg(i->to));
		break;
	default:
		die("no code for %s on csky", optab[i->op].name);
	}
}

static void
emitjtabs(Fn *fn, int id0, FILE *f)
{
	Blk *b;
	uint n;

	for (b=fn->start; b; b=b->link)
		if (b->jmp.type == Jjtab) {
			/* (the table is the function's alone, and goes
			 * with it) */
			fprintf(f, "\t.section .rodata.%.*s,\"a\"\n\t.balign 4\n",
				(int)strcspn(fn->name + (fn->name[0] == '"'), "\""),
				fn->name + (fn->name[0] == '"'));
			fprintf(f, "%sjt%d:\n", T.asloc, id0+b->id);
			for (n=0; n<b->ntab; n++)
				fprintf(f, "\t.long %sbb%d\n",
					T.asloc, id0+b->tab[n]->id);
			fputs("\t.previous\n", f);
		}
}

void
csky_emitfn(Fn *fn, FILE *f)
{
	static int id0;
	int needfp, regsave, save[NGPR], nsave, *r, c, lbl, k, pos, n, fuse, high, leaf;
	Blk *b, *s;
	Ins *i;
	E *e;
	char *idx, *bz, *bzop[2];
	Ins *last;

	e = &(E){.f = f, .fn = fn};
	/* r8 is set up only where sp moves (salloc) or something
	 * finds the frame by it: landing pads.  Unwind tables alone
	 * describe it from sp, as elsewhere the frame is addressed from sp, whose name r8
	 * takes */
	/* (a table with no pad to enter, as a noexcept function's, needs no
	 * frame pointer) */
	needfp = fn->eh_lp || (fn->ehtab && (fn->nehpad || fn->nehspec))
		|| fn->dynalloc;
	for (b=fn->start; b; b=b->link)
		for (i=b->ins; i<&b->ins[b->nins]; i++)
			if (i->op == Osalloc)
				needfp = 1;
	rname[R8] = needfp ? "r8" : "sp";
	/* push and pop take r4 up to some register, and r15: the
	 * frame pointer and every callee-save in use */
	high = needfp ? 8 : 3;
	for (r=csky_rclob; *r>=0; r++)
		if (fn->reg & BIT(*r)) {
			n = atoi(rname[*r] + 1);
			if (n > high)
				high = n;
		}
	regsave = 0;
	for (b=fn->start; b; b=b->link)
		for (i=b->ins; i<&b->ins[b->nins]; i++)
			if (i->op == Ocall && rtype(i->arg[0]) == RCon
			&& fn->con[i->arg[0].val].type == CAddr) {
				char *nm = str(fn->con[i->arg[0].val].sym.id);

				if (strcmp(nm, "__pathb_bsetjmp") == 0
				|| strcmp(nm, "__pathb_unwind_init") == 0)
					regsave = needfp = 1;
			}
	/* the epilogue gives the caller all of its registers back,
	 * whatever a longjmp left in them */
	if (regsave) {
		high = 11;
		rname[R8] = "r8";
	}
	nsave = 0;
	for (n=4; n<=high; n++)
		save[nsave++] = n;
	/* lr stays where it is in a function that calls nothing (a jump
	 * table may use it for its index) and saves no register */
	leaf = !needfp && high < 4 && !fn->vararg;
	for (b=fn->start; leaf && b; b=b->link) {
		if (b->jmp.type == Jjtab)
			leaf = 0;
		for (i=b->ins; i<&b->ins[b->nins]; i++)
			if (i->op == Ocall)
				leaf = 0;
	}
	if (!leaf)
		save[nsave++] = 15;
	e->fsz = 4 * (uint64_t)fn->slot;
	e->nsave = nsave;
	e->fsz = (e->fsz + 7) & -8;
	if (e->fsz > INT32_MAX/2)
		die("frame too large");
	if (regsave) {
		e->save = e->fsz;
		e->fsz += 32;
	}
	e->argoff = e->fsz + 4 * nsave;
	e->needfp = needfp;
	e->fp = "sp";
	for (b=fn->start; b; b=b->link)
		for (i=b->ins; i<&b->ins[b->nins]; i++)
			if (i->op == Osalloc)
				e->fp = "r8";

	emitfnlnk(fn->name, &fn->lnk, f);
	if (!nounwind)
		fputs("\t.cfi_startproc\n", f);
	ehfnbegin(fn, f);
	if (fn->vararg) {
		fputs("\tsubi sp, sp, 16\n", f);
		for (k=0; k<4; k++)
			fprintf(f, "\tst.w r%d, (sp, %d)\n", k, 4*k);
	}
	if (high >= 4)
		fprintf(f, "\tpush r4-r%d, r15\n", high);
	else if (!leaf)
		fputs("\tpush r15\n", f);
	if (!nounwind) {
		n = 4*nsave + (fn->vararg ? 16 : 0);
		fprintf(f, "\t.cfi_def_cfa_offset %d\n", n);
		for (k=0; k<nsave; k++)
			fprintf(f, "\t.cfi_offset %d, %d\n",
				save[k], 4*k - n + (fn->vararg ? 16 : 0));
	}
	if (e->fsz)
		addimm("sp", "sp", -(int64_t)e->fsz, e);
	if (needfp)
		fputs("\tmov r8, sp\n", f);
	if (!nounwind) {
		if (e->fsz)
			fprintf(f, "\t.cfi_def_cfa_offset %"PRIu64"\n",
				e->fsz + 4*nsave + (fn->vararg ? 16 : 0));
		if (needfp)
			fputs("\t.cfi_def_cfa_register 8\n", f);
	}

	for (lbl=0, b=fn->start; b; b=b->link) {
		if (lbl || b->npred > 1 || b->keep)
			fprintf(f, "%sbb%d:\n", T.asloc, id0+b->id);
		/* the unwinder leaves sp as the call had it */
		if (ehlpbegin(fn, b, f) && !fn->dynalloc)
			fputs("\tmov sp, r8\n", f);
		fuse = 0;
		/* a test against 0 the branch takes is a bnez or bez */
		bz = 0;
		bzop[0] = "jbnez";
		bzop[1] = "jbez";
		for (last=&b->ins[b->nins]; last>b->ins && (last-1)->op == Onop;)
			last--;
		for (i=b->ins; i!=&b->ins[b->nins]; i++) {
			if (i->op == Onop)
				continue;
			if (iscmp(i->op, &k, &c) && req(i->to, R) && i == last-1
			&& (c == Cisge || c == Cisgt || c == Cisle || c == Cislt)
			&& rtype(i->arg[1]) == RCon && ival(i->arg[1], e) == 0
			&& rtype(i->arg[0]) == RTmp) {
				/* blz, bhsz, bhz and blsz */
				bz = reg(i->arg[0]);
				bzop[0] = c == Cisge ? "jbhsz" : c == Cisgt ? "jbhz"
					: c == Cisle ? "jblsz" : "jblz";
				bzop[1] = c == Cisge ? "jblz" : c == Cisgt ? "jblsz"
					: c == Cisle ? "jbhz" : "jbhsz";
				fuse = 1;
				continue;
			}
			if (iscmp(i->op, &k, &c)) {
				assert(k == Kw && c < NCmpI);
				if (req(i->to, R) && i == last-1
				&& (c == Cieq || c == Cine)
				&& rtype(i->arg[1]) == RCon && ival(i->arg[1], e) == 0
				&& rtype(i->arg[0]) == RTmp) {
					bz = reg(i->arg[0]);
					fuse = c == Cine ? 1 : -1;
					continue;
				}
				pos = cmp(i, c, e);
				if (req(i->to, R)) {
					/* for the branch */
					fuse = pos ? 1 : -1;
					continue;
				}
				fprintf(f, "\t%s %s\n", pos ? "mvc" : "mvcv",
					reg(i->to));
				fuse = b->jmp.type == Jjnz
					&& req(b->jmp.arg, i->to)
					? (pos ? 1 : -1) : 0;
				continue;
			}
			if (b->jmp.type < Jjfieq || b->jmp.type > Jjfiult)
				fuse = 0;
			if (i->op == Ocall) {
				ehcsbegin(fn, b, i, f);
				emitins(i, e);
				ehcsend(fn, b, i, f);
				continue;
			}
			emitins(i, e);
		}
		lbl = 1;
		switch (b->jmp.type) {
		case Jhlt:
			fputs("\tbkpt\n", f);
			break;
		case Jret0:
			if (needfp)
				fputs("\tmov sp, r8\n", f);
			if (e->fsz)
				addimm("sp", "sp", e->fsz, e);
			if (!fn->vararg) {
				if (high >= 4)
					fprintf(f, "\tpop r4-r%d, r15\n", high);
				else
					fputs(leaf ? "\trts\n" : "\tpop r15\n", f);
				break;
			}
			/* pop returns: the variadic area is above */
			for (k=0; k<nsave; k++)
				fprintf(f, "\tld.w r%d, (sp, %d)\n", save[k], 4*k);
			addimm("sp", "sp", 4*nsave + 16, e);
			fputs("\trts\n", f);
			break;
		case Jjmp:
		Jmp:
			if (b->s1 != b->link)
				fprintf(f, "\tjbr %sbb%d\n",
					T.asloc, id0+b->s1->id);
			else
				lbl = 0;
			break;
		case Jjtab:
			/* an index below the table's size jumps through
			 * it; lr is free here, the epilogue restores it */
			if (b->ntab > 65536)
				die("jump table too large");
			if (rtype(b->jmp.arg) == RSlot) {
				mem("ld.w", "r15", b->jmp.arg, 4, e);
				idx = "r15";
			} else
				idx = reg(b->jmp.arg);
			fprintf(f, "\tcmphsi %s, %u\n", idx, b->ntab);
			fprintf(f, "\tjbt %sbb%d\n", T.asloc, id0+b->s1->id);
			fprintf(f, "\tlrw "SCRATCH", %sjt%d\n",
				T.asloc, id0+b->id);
			fprintf(f, "\tldr.w "SCRATCH", ("SCRATCH", %s << 2)\n",
				idx);
			fputs("\tjmp "SCRATCH"\n", f);
			break;
		default:
			c = b->jmp.type - Jjf;
			if (c < 0 || c >= NCmpI || !fuse)
				die("unhandled jump %d", b->jmp.type);
			goto Branch;
		case Jjnz:
			if (!fuse) {
				/* spill leaves the condition in its
				 * slot when no register is left */
				if (rtype(b->jmp.arg) == RSlot) {
					mem("ld.w", SCRATCH, b->jmp.arg, 4, e);
					bz = SCRATCH;
				} else
					bz = reg(b->jmp.arg);
			}
		Branch:
			/* n: the branch to s2 is taken when C is n */
			n = fuse == -1;
			if (b->link == b->s2) {
				s = b->s1;
				b->s1 = b->s2;
				b->s2 = s;
				n = !n;
			}
			if (bz)
				fprintf(f, "\t%s %s, %sbb%d\n",
					bzop[n ? 0 : 1], bz,
					T.asloc, id0+b->s2->id);
			else
				fprintf(f, "\t%s %sbb%d\n", n ? "jbt" : "jbf",
					T.asloc, id0+b->s2->id);
			goto Jmp;
		}
	}
	if (!nounwind)
		fputs("\t.cfi_endproc\n", f);
	elf_emitfnfin(fn->name, f);
	ehfnend(fn, f);
	emitjtabs(fn, id0, f);
	id0 += fn->nblk;
}
