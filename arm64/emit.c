#include "all.h"

typedef struct E E;

struct E {
	FILE *f;
	Fn *fn;
	uint64_t frame;
	uint padding;
};

#define CMP(X) \
	X(Cieq,       "eq", "ne") \
	X(Cine,       "ne", "eq") \
	X(Cisge,      "ge", "lt") \
	X(Cisgt,      "gt", "le") \
	X(Cisle,      "le", "gt") \
	X(Cislt,      "lt", "ge") \
	X(Ciuge,      "cs", "cc") \
	X(Ciugt,      "hi", "ls") \
	X(Ciule,      "ls", "hi") \
	X(Ciult,      "cc", "cs") \
	X(NCmpI+Cfeq, "eq", "ne") \
	X(NCmpI+Cfge, "ge", "lt") \
	X(NCmpI+Cfgt, "gt", "le") \
	X(NCmpI+Cfle, "ls", "hi") \
	X(NCmpI+Cflt, "mi", "pl") \
	X(NCmpI+Cfne, "ne", "eq") \
	X(NCmpI+Cfo,  "vc", "vs") \
	X(NCmpI+Cfuo, "vs", "vc")

enum {
	Ki = -1, /* matches Kw and Kl */
	Ka = -2, /* matches all classes */
};

static struct {
	short op;
	short cls;
	char *fmt;
} omap[] = {
	{ Oadd,    Ki, "add %=, %0, %1" },
	{ Oadd,    Ka, "fadd %=, %0, %1" },
	{ Osub,    Ki, "sub %=, %0, %1" },
	{ Osub,    Ka, "fsub %=, %0, %1" },
	{ Oneg,    Ki, "neg %=, %0" },
	{ Oneg,    Ka, "fneg %=, %0" },
	{ Oand,    Ki, "and %=, %0, %1" },
	{ Oor,     Ki, "orr %=, %0, %1" },
	{ Oxor,    Ki, "eor %=, %0, %1" },
	{ Osar,    Ki, "asr %=, %0, %1" },
	{ Oshr,    Ki, "lsr %=, %0, %1" },
	{ Oshl,    Ki, "lsl %=, %0, %1" },
	{ Omul,    Ki, "mul %=, %0, %1" },
	{ Omul,    Ka, "fmul %=, %0, %1" },
	{ Odiv,    Ki, "sdiv %=, %0, %1" },
	{ Odiv,    Ka, "fdiv %=, %0, %1" },
	{ Oudiv,   Ki, "udiv %=, %0, %1" },
	{ Orem,    Ki, "sdiv %?, %0, %1\n\tmsub\t%=, %?, %1, %0" },
	{ Ourem,   Ki, "udiv %?, %0, %1\n\tmsub\t%=, %?, %1, %0" },
	{ Ocopy,   Ki, "mov %=, %0" },
	{ Ocopy,   Ka, "fmov %=, %0" },
	{ Oswap,   Ki, "mov %?, %0\n\tmov\t%0, %1\n\tmov\t%1, %?" },
	{ Oswap,   Ka, "fmov %?, %0\n\tfmov\t%0, %1\n\tfmov\t%1, %?" },
	{ Ostoreb, Kw, "strb %W0, %M1" },
	{ Ostoreh, Kw, "strh %W0, %M1" },
	{ Ostorew, Kw, "str %W0, %M1" },
	{ Ostorel, Kw, "str %L0, %M1" },
	{ Ostores, Kw, "str %S0, %M1" },
	{ Ostored, Kw, "str %D0, %M1" },
	{ Oloadsb, Ki, "ldrsb %=, %M0" },
	{ Oloadub, Ki, "ldrb %W=, %M0" },
	{ Oloadsh, Ki, "ldrsh %=, %M0" },
	{ Oloaduh, Ki, "ldrh %W=, %M0" },
	{ Oloadsw, Kw, "ldr %=, %M0" },
	{ Oloadsw, Kl, "ldrsw %=, %M0" },
	{ Oloaduw, Ki, "ldr %W=, %M0" },
	{ Oload,   Ka, "ldr %=, %M0" },
	{ Oextsb,  Ki, "sxtb %=, %W0" },
	{ Oextub,  Ki, "uxtb %W=, %W0" },
	{ Oextsh,  Ki, "sxth %=, %W0" },
	{ Oextuh,  Ki, "uxth %W=, %W0" },
	{ Oextsw,  Ki, "sxtw %L=, %W0" },
	{ Oextuw,  Ki, "mov %W=, %W0" },
	{ Oexts,   Kd, "fcvt %=, %S0" },
	{ Otruncd, Ks, "fcvt %=, %D0" },
	{ Ocast,   Kw, "fmov %=, %S0" },
	{ Ocast,   Kl, "fmov %=, %D0" },
	{ Ocast,   Ks, "fmov %=, %W0" },
	{ Ocast,   Kd, "fmov %=, %L0" },
	{ Ostosi,  Ka, "fcvtzs %=, %S0" },
	{ Ostoui,  Ka, "fcvtzu %=, %S0" },
	{ Odtosi,  Ka, "fcvtzs %=, %D0" },
	{ Odtoui,  Ka, "fcvtzu %=, %D0" },
	{ Oswtof,  Ka, "scvtf %=, %W0" },
	{ Ouwtof,  Ka, "ucvtf %=, %W0" },
	{ Osltof,  Ka, "scvtf %=, %L0" },
	{ Oultof,  Ka, "ucvtf %=, %L0" },
	{ Ocall,   Kw, "blr %L0" },

	{ Oacmp,   Ki, "cmp %0, %1" },
	{ Oacmn,   Ki, "cmn %0, %1" },
	{ Oafcmp,  Ka, "fcmpe %0, %1" },

#define X(c, str, _) \
	{ Oflag+c, Ki, "cset %=, " str },
	CMP(X)
#undef X
	{ NOp, 0, 0 }
};

enum {
	V31 = 0x1fffffff,  /* local name for V31 */
};

static char *
rname(int r, int k)
{
	static char buf[4];

	if (r == SP) {
		assert(k == Kl);
		sprintf(buf, "sp");
	}
	else if (R0 <= r && r <= LR)
		switch (k) {
		default: die("invalid class");
		case Kw: sprintf(buf, "w%d", r-R0); break;
		case Kx:
		case Kl: sprintf(buf, "x%d", r-R0); break;
		}
	else if (V0 <= r && r <= V30)
		switch (k) {
		default: die("invalid class");
		case Ks: sprintf(buf, "s%d", r-V0); break;
		case Kx:
		case Kd: sprintf(buf, "d%d", r-V0); break;
		}
	else if (r == V31)
		switch (k) {
		default: die("invalid class");
		case Ks: sprintf(buf, "s31"); break;
		case Kd: sprintf(buf, "d31"); break;
		}
	else
		die("invalid register");
	return buf;
}

static uint64_t
slot(Ref r, E *e)
{
	int s;

	s = rsval(r);
	if (s == -1)
		return 16 + e->frame;
	if (s < 0) {
		if (e->fn->vararg && !T.apple)
			return 16 + e->frame + 192 - (s+2);
		else
			return 16 + e->frame - (s+2);
	} else
		return 16 + e->padding + 4 * s;
}

static void
emitf(char *s, Ins *i, E *e)
{
	Ref r;
	int k, c;
	Con *pc;
	uint64_t n;
	uint sp;

	fputc('\t', e->f);

	sp = 0;
	for (;;) {
		k = i->cls;
		while ((c = *s++) != '%')
			if (c == ' ' && !sp) {
				fputc('\t', e->f);
				sp = 1;
			} else if (!c) {
				fputc('\n', e->f);
				return;
			} else
				fputc(c, e->f);
	Switch:
		switch ((c = *s++)) {
		default:
			die("invalid escape");
		case 'W':
			k = Kw;
			goto Switch;
		case 'L':
			k = Kl;
			goto Switch;
		case 'S':
			k = Ks;
			goto Switch;
		case 'D':
			k = Kd;
			goto Switch;
		case '?':
			if (KBASE(k) == 0)
				fputs(rname(IP1, k), e->f);
			else
				fputs(rname(V31, k), e->f);
			break;
		case '=':
		case '0':
			r = c == '=' ? i->to : i->arg[0];
			assert(isreg(r) || req(r, TMP(V31)));
			fputs(rname(r.val, k), e->f);
			break;
		case '1':
			r = i->arg[1];
			switch (rtype(r)) {
			default:
				die("invalid second argument");
			case RTmp:
				assert(isreg(r));
				fputs(rname(r.val, k), e->f);
				break;
			case RCon:
				pc = &e->fn->con[r.val];
				n = pc->bits.i;
				assert(pc->type == CBits);
				if (n >> 24) {
					assert(arm64_logimm(n, k));
					fprintf(e->f, "#%"PRIu64, n);
				} else if (n & 0xfff000) {
					assert(!(n & ~0xfff000ull));
					fprintf(e->f, "#%"PRIu64", lsl #12",
						n>>12);
				} else {
					assert(!(n & ~0xfffull));
					fprintf(e->f, "#%"PRIu64, n);
				}
				break;
			}
			break;
		case 'M':
			c = *s++;
			assert(c == '0' || c == '1' || c == '=');
			r = c == '=' ? i->to : i->arg[c - '0'];
			switch (rtype(r)) {
			default:
				die("todo (arm emit): unhandled ref");
			case RTmp:
				assert(isreg(r));
				fprintf(e->f, "[%s]", rname(r.val, Kl));
				break;
			case RSlot:
				fprintf(e->f, "[x29, %"PRIu64"]", slot(r, e));
				break;
			}
			break;
		}
	}
}

static void
loadaddr(Con *c, char *rn, E *e)
{
	char *p, *l, *s;

	switch (c->sym.type) {
	default:
		die("unreachable");
	case SGlo:
		if (T.apple)
			/* no addend on the page relocations: the assembler encodes sym+off@page as a relocation ld64 does not
			 * support, so the offset is added after the address (a 12-bit immediate, as the addresses of literals are) */
			s = "\tadrp\tR, S@page\n"
			    "\tadd\tR, R, S@pageoff\n";
		else
			s = "\tadrp\tR, SO\n"
			    "\tadd\tR, R, #:lo12:SO\n";
		break;
	case SExtThr:
		if (!T.apple)
			break;  /* ELF: the initial-exec sequence below, after the names are made */
		/* fall through */
	case SThr:
		if (T.apple)
			s = "\tadrp\tR, S@tlvppage\n"
			    "\tldr\tR, [R, S@tlvppageoff]\n";
		else
			s = "\tmrs\tR, tpidr_el0\n"
			    "\tadd\tR, R, #:tprel_hi12:SO, lsl #12\n"
			    "\tadd\tR, R, #:tprel_lo12_nc:SO\n";
		break;
	case SExt:
		assert(c->bits.i == 0);
		if (T.apple)
			s = "\tadrp\tR, S@gotpage\n"
			    "\tldr\tR, [R, S@gotpageoff]\n";
		else
			s = "\tadrp\tR, :got:S\n"
			    "\tldr\tR, [R, #:got_lo12:S]\n";
		break;
	}

	l = str(c->sym.id);
	p = l[0] == '"' ? "" : T.assym;
	if (c->sym.type == SExtThr && !T.apple) {
		/* ELF, initial-exec: the variable's offset from the thread pointer is in its GOT entry (libstdc++'s and
		 * libc's thread_local variables live in shared objects). The scratch is x16, or x17 when the destination is
		 * x16; the destination takes the sum last. */
		char *t = strcmp(rn, "x16") == 0 ? "x17" : "x16";
		assert(c->bits.i == 0);
		fprintf(e->f, "\tmrs\t%s, tpidr_el0\n"
		              "\tadrp\t%s, :gottprel:%s%s\n"
		              "\tldr\t%s, [%s, #:gottprel_lo12:%s%s]\n"
		              "\tadd\t%s, %s, %s\n",
		        rn, t, p, l, t, t, p, l, rn, rn, t);
		return;
	}
	if (T.apple && c->sym.type == SGlo && (c->bits.i > 4095 || c->bits.i < -4095)) {
		/* a page relocation with the addend: the assembler emits ARM64_RELOC_ADDEND before PAGE21 and PAGEOFF12, and
		 * ld64 resolves sym+off to the address the 12-bit form below gives for smaller offsets */
		fprintf(e->f, "\tadrp\t%s, %s%s%+"PRIi64"@page\n"
		              "\tadd\t%s, %s, %s%s%+"PRIi64"@pageoff\n",
		        rn, p, l, c->bits.i, rn, rn, p, l, c->bits.i);
		return;
	}
	for (; *s; s++)
		switch (*s) {
		default:
			fputc(*s, e->f);
			break;
		case 'R':
			fputs(rn, e->f);
			break;
		case 'S':
			fputs(p, e->f);
			fputs(l, e->f);
			break;
		case 'O':
			if (c->bits.i)
				/* todo, handle large offsets */
				fprintf(e->f, "+%"PRIi64, c->bits.i);
			break;
		}
	if (T.apple && c->sym.type == SGlo && c->bits.i) {
		int64_t o = c->bits.i;
		if (o > 0)
			fprintf(e->f, "\tadd\t%s, %s, #%"PRIi64"\n", rn, rn, o);
		else
			fprintf(e->f, "\tsub\t%s, %s, #%"PRIi64"\n", rn, rn, -o);
	}
}

static void
loadcon(Con *c, int r, int k, E *e)
{
	char *rn;
	int64_t n;
	int w, sh;

	w = KWIDE(k);
	rn = rname(r, k);
	n = c->bits.i;
	if (c->type == CAddr) {
		rn = rname(r, Kl);
		loadaddr(c, rn, e);
		return;
	}
	assert(c->type == CBits);
	if (!w)
		n = (int32_t)n;
	if ((n | 0xffff) == -1 || arm64_logimm(n, k)) {
		fprintf(e->f, "\tmov\t%s, #%"PRIi64"\n", rn, n);
	} else {
		fprintf(e->f, "\tmov\t%s, #%d\n",
			rn, (int)(n & 0xffff));
		for (sh=16; n>>=16; sh+=16) {
			if ((!w && sh == 32) || sh == 64)
				break;
			fprintf(e->f, "\tmovk\t%s, #0x%x, lsl #%d\n",
				rn, (uint)(n & 0xffff), sh);
		}
	}
}

static void emitins(Ins *, E *);

static int
fixarg(Ref *pr, int sz, int t, E *e)
{
	Ins *i;
	Ref r;
	uint64_t s;

	r = *pr;
	if (rtype(r) == RSlot) {
		s = slot(r, e);
		if (s > sz * 4095u) {
			if (t < 0)
				return 1;
			i = &(Ins){Oaddr, Kl, TMP(t), {r}};
			emitins(i, e);
			*pr = TMP(t);
		}
	}
	return 0;
}

/* the vector ops (vec.c), in NEON: a vector value is a Kd temporary in a v register; a memory
 * operand (an address, or a slot) goes through emitf's %M. */
static int
vn(Ref r)
{
	return r.val - V0;
}

static void
vop3(E *e, const char *mn, const char *ar, Ins *i)
{
	fprintf(e->f, "\t%s\tv%d.%s, v%d.%s, v%d.%s\n", mn, vn(i->to), ar, vn(i->arg[0]), ar, vn(i->arg[1]), ar);
}

static void
vecemit(Ins *i, E *e)
{
	char buf[128];
	int j;

	switch (i->op) {
	case Ovecload:
		sprintf(buf, "ldr\tq%d, %%M0", vn(i->to));
		emitf(buf, i, e);
		break;
	case Ovecstore:
		sprintf(buf, "str\tq%d, %%M1", vn(i->arg[0]));
		emitf(buf, i, e);
		break;
	case Ovecload8:
		sprintf(buf, "ldr\td%d, %%M0", vn(i->to));
		emitf(buf, i, e);
		break;
	case Ovecstore8:
		sprintf(buf, "str\td%d, %%M1", vn(i->arg[0]));
		emitf(buf, i, e);
		break;
	case Ovecbcastw:
		fprintf(e->f, "\tdup\tv%d.4s, %s\n", vn(i->to), rname(i->arg[0].val, Kw));
		break;
	case Ovecbcasts:
		fprintf(e->f, "\tdup\tv%d.4s, v%d.s[0]\n", vn(i->to), vn(i->arg[0]));
		break;
	case Ovecbcastd:
		fprintf(e->f, "\tdup\tv%d.2d, v%d.d[0]\n", vn(i->to), vn(i->arg[0]));
		break;
	case Ovecaddw: vop3(e, "add", "4s", i); break;
	case Ovecsubw: vop3(e, "sub", "4s", i); break;
	case Ovecmulw: vop3(e, "mul", "4s", i); break;
	case Ovecandw: vop3(e, "and", "16b", i); break;
	case Ovecorw: vop3(e, "orr", "16b", i); break;
	case Ovecxorw: vop3(e, "eor", "16b", i); break;
	case Ovecadds: vop3(e, "fadd", "4s", i); break;
	case Ovecsubs: vop3(e, "fsub", "4s", i); break;
	case Ovecmuls: vop3(e, "fmul", "4s", i); break;
	case Ovecdivs: vop3(e, "fdiv", "4s", i); break;
	case Ovecaddd: vop3(e, "fadd", "2d", i); break;
	case Ovecsubd: vop3(e, "fsub", "2d", i); break;
	case Ovecmuld: vop3(e, "fmul", "2d", i); break;
	case Ovecdivd: vop3(e, "fdiv", "2d", i); break;
	case Ovecext0w: case Ovecext1w: case Ovecext2w: case Ovecext3w:
		j = i->op - Ovecext0w;
		fprintf(e->f, "\tmov\t%s, v%d.s[%d]\n", rname(i->to.val, Kw), vn(i->arg[0]), j);
		break;
	case Ovecext0s: case Ovecext1s: case Ovecext2s: case Ovecext3s:
		j = i->op - Ovecext0s;
		fprintf(e->f, "\tmov\ts%d, v%d.s[%d]\n", vn(i->to), vn(i->arg[0]), j);
		break;
	case Ovecext0d: case Ovecext1d:
		j = i->op - Ovecext0d;
		fprintf(e->f, "\tmov\td%d, v%d.d[%d]\n", vn(i->to), vn(i->arg[0]), j);
		break;
	case Ovecpack02:
		fprintf(e->f, "\tuzp1\tv%d.4s, v%d.4s, v%d.4s\n", vn(i->to), vn(i->arg[0]), vn(i->arg[0]));
		break;
	case Ovecunpckl32: vop3(e, "zip1", "4s", i); break;
	case Ovecunpckh32: vop3(e, "zip2", "4s", i); break;
	case Ovecshufe: vop3(e, "uzp1", "4s", i); break;
	case Ovecshufo: vop3(e, "uzp2", "4s", i); break;
	case Ovecunpcklpd: vop3(e, "zip1", "2d", i); break;
	case Ovecunpckhpd: vop3(e, "zip2", "2d", i); break;
	case Ovecsrlq32:
		fprintf(e->f, "\tushr\tv%d.2d, v%d.2d, #32\n", vn(i->to), vn(i->arg[0]));
		break;
	case Ovecceqw: vop3(e, "cmeq", "4s", i); break;
	case Ovecgtw: vop3(e, "cmgt", "4s", i); break;
	case Ovecandn:	/* ~a & b: bic takes b and clears the bits of a */
		fprintf(e->f, "\tbic\tv%d.16b, v%d.16b, v%d.16b\n", vn(i->to), vn(i->arg[1]), vn(i->arg[0]));
		break;
	case Ovecfeqs: vop3(e, "fcmeq", "4s", i); break;
	case Ovecfeqd: vop3(e, "fcmeq", "2d", i); break;
	case Ovecflts:	/* a < b is b > a */
		fprintf(e->f, "\tfcmgt\tv%d.4s, v%d.4s, v%d.4s\n", vn(i->to), vn(i->arg[1]), vn(i->arg[0]));
		break;
	case Ovecfltd:
		fprintf(e->f, "\tfcmgt\tv%d.2d, v%d.2d, v%d.2d\n", vn(i->to), vn(i->arg[1]), vn(i->arg[0]));
		break;
	case Ovecfles:
		fprintf(e->f, "\tfcmge\tv%d.4s, v%d.4s, v%d.4s\n", vn(i->to), vn(i->arg[1]), vn(i->arg[0]));
		break;
	case Ovecfled:
		fprintf(e->f, "\tfcmge\tv%d.2d, v%d.2d, v%d.2d\n", vn(i->to), vn(i->arg[1]), vn(i->arg[0]));
		break;
	case Ovecw2d:	/* the low two int32 to two doubles */
		fprintf(e->f, "\tsxtl\tv%d.2d, v%d.2s\n\tscvtf\tv%d.2d, v%d.2d\n",
			vn(i->to), vn(i->arg[0]), vn(i->to), vn(i->to));
		break;
	case Ovecd2w:	/* two doubles to two int32, the high half zeroed */
		fprintf(e->f, "\tfcvtzs\tv%d.2d, v%d.2d\n\txtn\tv%d.2s, v%d.2d\n",
			vn(i->to), vn(i->arg[0]), vn(i->to), vn(i->to));
		break;
	default:
		die("arm64: no vector code for %s", optab[i->op].name);
	}
}

static void
emitins(Ins *i, E *e)
{
	if (!strncmp(optab[i->op].name, "vec", 3)) {
		vecemit(i, e);
		return;
	}
	if (i->op == Ocopy && i->cls == Kd && rtype(i->to) == RTmp && rtype(i->arg[0]) == RTmp
	&& i->to.val >= V0 && i->arg[0].val >= V0) {
		/* a double or a vector: the whole v register (fmov would keep the low 64 bits only) */
		if (i->to.val != i->arg[0].val)
			fprintf(e->f, "\tmov\tv%d.16b, v%d.16b\n", vn(i->to), vn(i->arg[0]));
		return;
	}
	char *l, *p, *rn;
	uint64_t s;
	int o, t;
	Ref r;
	Con *c;

	switch (i->op) {
	default:
		if (isload(i->op))
			fixarg(&i->arg[0], loadsz(i), IP1, e);
		if (isstore(i->op)) {
			t = T.apple ? -1 : R18;
			if (fixarg(&i->arg[1], storesz(i), t, e)) {
				if (req(i->arg[0], TMP(IP1))) {
					t = i->op == Ostorel || i->op == Ostored;
					fprintf(e->f,
						"\tfmov\t%c31, %c17\n",
						"sd"[t], "wx"[t]);
					i->arg[0] = TMP(V31);
					i->op = t ? Ostored : Ostores;
				}
				fixarg(&i->arg[1], storesz(i), IP1, e);
			}
		}
	Table:
		/* most instructions are just pulled out of
		 * the table omap[], some special cases are
		 * detailed below */
		for (o=0;; o++) {
			/* this linear search should really be a binary
			 * search */
			if (omap[o].op == NOp)
				die("no match for %s(%c)",
					optab[i->op].name, "wlsd"[i->cls]);
			if (omap[o].op == i->op)
			if (omap[o].cls == i->cls || omap[o].cls == Ka
			|| (omap[o].cls == Ki && KBASE(i->cls) == 0))
				break;
		}
		emitf(omap[o].fmt, i, e);
		break;
	case Onop:
		break;
	case Ocopy:
		if (req(i->to, i->arg[0]))
			break;
		if (rtype(i->to) == RSlot) {
			r = i->to;
			if (!isreg(i->arg[0])) {
				i->to = TMP(IP1);
				emitins(i, e);
				i->arg[0] = i->to;
			}
			i->op = Ostorew + i->cls;
			i->cls = Kw;
			i->arg[1] = r;
			emitins(i, e);
			break;
		}
		assert(isreg(i->to));
		switch (rtype(i->arg[0])) {
		case RCon:
			c = &e->fn->con[i->arg[0].val];
			loadcon(c, i->to.val, i->cls, e);
			break;
		case RSlot:
			i->op = Oload;
			emitins(i, e);
			break;
		default:
			assert(i->to.val != IP1);
			goto Table;
		}
		break;
	case Oaddr:
		assert(rtype(i->arg[0]) == RSlot);
		rn = rname(i->to.val, Kl);
		s = slot(i->arg[0], e);
		if (s <= 4095)
			fprintf(e->f, "\tadd\t%s, x29, #%"PRIu64"\n", rn, s);
		else if (s <= 65535)
			fprintf(e->f,
				"\tmov\t%s, #%"PRIu64"\n"
				"\tadd\t%s, x29, %s\n",
				rn, s, rn, rn
			);
		else
			fprintf(e->f,
				"\tmov\t%s, #%"PRIu64"\n"
				"\tmovk\t%s, #%"PRIu64", lsl #16\n"
				"\tadd\t%s, x29, %s\n",
				rn, s & 0xFFFF, rn, s >> 16, rn, rn
			);
		break;
	case Ocall:
		if (rtype(i->arg[0]) != RCon)
			goto Table;
		c = &e->fn->con[i->arg[0].val];
		if (c->type != CAddr
		|| (c->sym.type & SThr)
		|| c->bits.i)
			die("invalid call argument");
		l = str(c->sym.id);
		p = l[0] == '"' ? "" : T.assym;
		fprintf(e->f, "\tbl\t%s%s\n", p, l);
		break;
	case Osalloc:
		emitf("sub sp, sp, %0", i, e);
		if (!req(i->to, R))
			emitf("mov %=, sp", i, e);
		break;
	case Odbgloc:
		emitdbgloc(i->arg[0].val, i->arg[1].val, e->f);
		break;
	}
}

static void
framelayout(E *e)
{
	int *r;
	uint o;
	uint64_t f;

	uint ov = 0;

	for (o=0, r=arm64_rclob; *r>=0; r++)
		if (*r >= V0)
			ov += 1 & (e->fn->reg >> *r);
		else
			o += 1 & (e->fn->reg >> *r);
	f = e->fn->slot;
	f = (f + 3) & -4;
	o += o & 1;
	e->padding = 4*(f-e->fn->slot);
	e->frame = 4*f + 8*o + 16*ov;
}

/*

  Stack-frame layout:

  +=============+
  | varargs     |
  |  save area  |
  +-------------+
  | callee-save |  ^
  |  registers  |  |
  +-------------+  |
  |    ...      |  |
  | spill slots |  |
  |    ...      |  | e->frame
  +-------------+  |
  |    ...      |  |
  |   locals    |  |
  |    ...      |  |
  +-------------+  |
  | e->padding  |  v
  +-------------+
  |  saved x29  |
  |  saved x30  |
  +=============+ <- x29

*/

void
arm64_emitfn(Fn *fn, FILE *out)
{
	static char *ctoa[][2] = {
	#define X(c, s, n) [c] = {s, n},
		CMP(X)
	#undef X
	};
	static int id0;
	int s, n, c, lbl, unw, *r;
	uint64_t o;
	int64_t sv;
	Blk *b, *t;
	Ins *i, ld;
	E *e;

	e = &(E){.f = out, .fn = fn};
	if (T.apple)
		e->fn->lnk.align = 4;
	/* DWARF CFI for functions that make calls (see amd64_sysv_emitfn). Apple arm64 writes it too: its unwinder reads
	   these FDEs from __TEXT,__eh_frame, the same as ELF's, and the exception tables need them. */
	unw = !fn->leaf;
	emitfnlnk(e->fn->name, &e->fn->lnk, e->f);
	if (unw)
		fputs("\t.cfi_startproc\n", e->f);
	ehfnbegin(e->fn, e->f);
	fputs("\thint\t#34\n", e->f);
	framelayout(e);

	if (e->fn->vararg && !T.apple) {
		for (n=7; n>=0; n--)
			fprintf(e->f, "\tstr\tq%d, [sp, -16]!\n", n);
		for (n=7; n>=0; n-=2)
			fprintf(e->f, "\tstp\tx%d, x%d, [sp, -16]!\n", n-1, n);
	}

	if (e->frame + 16 <= 512)
		fprintf(e->f,
			"\tstp\tx29, x30, [sp, -%"PRIu64"]!\n",
			e->frame + 16
		);
	else if (e->frame <= 4095)
		fprintf(e->f,
			"\tsub\tsp, sp, #%"PRIu64"\n"
			"\tstp\tx29, x30, [sp, -16]!\n",
			e->frame
		);
	else if (e->frame <= 65535)
		fprintf(e->f,
			"\tmov\tx16, #%"PRIu64"\n"
			"\tsub\tsp, sp, x16\n"
			"\tstp\tx29, x30, [sp, -16]!\n",
			e->frame
		);
	else
		fprintf(e->f,
			"\tmov\tx16, #%"PRIu64"\n"
			"\tmovk\tx16, #%"PRIu64", lsl #16\n"
			"\tsub\tsp, sp, x16\n"
			"\tstp\tx29, x30, [sp, -16]!\n",
			e->frame & 0xFFFF, e->frame >> 16
		);
	fputs("\tmov\tx29, sp\n", e->f);
	/* CFA = x29 + o: the frame and the saved x29/x30 pair, plus the varargs save area below the frame. */
	o = e->frame + 16;
	if (e->fn->vararg && !T.apple)
		o += 192;
	if (unw)
		fprintf(e->f,
			"\t.cfi_def_cfa x29, %"PRIu64"\n"
			"\t.cfi_offset x29, -%"PRIu64"\n"
			"\t.cfi_offset x30, -%"PRIu64"\n",
			o, o, o - 8
		);
	s = (e->frame - e->padding) / 4;
	for (r=arm64_rclob; *r>=0; r++)
		if (e->fn->reg & BIT(*r)) {
			/* a q register needs a 16-aligned slot: after an odd number of x registers, the pad framelayout keeps */
			if (*r >= V0 && (e->padding + 4*s) % 16)
				s -= 2;
			s -= *r >= V0 ? 4 : 2;
			i = &(Ins){.arg = {TMP(*r), SLOT(s)}};
			i->op = *r >= V0 ? Ovecstore : Ostorel;
			/* the slot is read before the store: emitins rewrites an out-of-range slot operand into an address temporary */
			sv = slot(i->arg[1], e);
			emitins(i, e);
			if (unw)
				fprintf(e->f, "\t.cfi_offset %s, %"PRId64"\n",
					rname(*r, *r >= V0 ? Kd : Kl),
					(int64_t)sv - (int64_t)o);
		}

	for (lbl=0, b=e->fn->start; b; b=b->link) {
		/* The unwinder enters a pad with the stack pointer of the unwound call, which may still hold the call's
		   outgoing stack arguments; the epilogue's ldp needs sp at the frame (x29). With alloca the epilogue does this. */
		if (ehlpbegin(e->fn, b, e->f) && !e->fn->dynalloc)
			fputs("\tmov\tsp, x29\n", e->f);
		if (lbl || b->npred > 1)
			fprintf(e->f, "%s%d:\n", T.asloc, id0+b->id);
		for (i=b->ins; i!=&b->ins[b->nins]; i++) {
			if (i->op == Ocall)
				ehcsbegin(e->fn, b, i, e->f);
			emitins(i, e);
			if (i->op == Ocall)
				ehcsend(e->fn, b, i, e->f);
		}
		lbl = 1;
		switch (b->jmp.type) {
		case Jhlt:
			fprintf(e->f, "\tbrk\t#1000\n");
			break;
		case Jret0:
			/* The epilogue changes the CFA rules; the body's rules are restored after the ret. */
			if (unw)
				fprintf(e->f, "\t.cfi_remember_state\n");
			s = (e->frame - e->padding) / 4;
			for (r=arm64_rclob; *r>=0; r++)
				if (e->fn->reg & BIT(*r)) {
					if (*r >= V0 && (e->padding + 4*s) % 16)
						s -= 2;
					s -= *r >= V0 ? 4 : 2;
					/* a compound literal in a branch dies with the branch: emitins needs it after */
					if (*r >= V0)
						ld = (Ins){Ovecload, 0, TMP(*r), {SLOT(s)}};
					else
						ld = (Ins){Oload, Kl, TMP(*r), {SLOT(s)}};
					emitins(&ld, e);
				}
			if (e->fn->dynalloc)
				fputs("\tmov sp, x29\n", e->f);
			o = e->frame + 16;
			if (e->fn->vararg && !T.apple)
				o += 192;
			if (o <= 504)
				fprintf(e->f,
					"\tldp\tx29, x30, [sp], %"PRIu64"\n",
					o
				);
			else if (o - 16 <= 4095)
				fprintf(e->f,
					"\tldp\tx29, x30, [sp], 16\n"
					"\tadd\tsp, sp, #%"PRIu64"\n",
					o - 16
				);
			else if (o - 16 <= 65535)
				fprintf(e->f,
					"\tldp\tx29, x30, [sp], 16\n"
					"\tmov\tx16, #%"PRIu64"\n"
					"\tadd\tsp, sp, x16\n",
					o - 16
				);
			else
				fprintf(e->f,
					"\tldp\tx29, x30, [sp], 16\n"
					"\tmov\tx16, #%"PRIu64"\n"
					"\tmovk\tx16, #%"PRIu64", lsl #16\n"
					"\tadd\tsp, sp, x16\n",
					(o - 16) & 0xFFFF, (o - 16) >> 16
				);
			fprintf(e->f, "\tret\n");
			if (unw)
				fprintf(e->f, "\t.cfi_restore_state\n");
			break;
		case Jjmp:
		Jmp:
			if (b->s1 != b->link)
				fprintf(e->f,
					"\tb\t%s%d\n",
					T.asloc, id0+b->s1->id
				);
			else
				lbl = 0;
			break;
		default:
			c = b->jmp.type - Jjf;
			if (c < 0 || c > NCmp)
				die("unhandled jump %d", b->jmp.type);
			if (b->link == b->s2) {
				t = b->s1;
				b->s1 = b->s2;
				b->s2 = t;
				n = 0;
			} else
				n = 1;
			fprintf(e->f,
				"\tb%s\t%s%d\n",
				ctoa[c][n], T.asloc, id0+b->s2->id
			);
			goto Jmp;
		}
	}
	id0 += e->fn->nblk;
	if (unw)
		fprintf(out, "\t.cfi_endproc\n");
	if (!T.apple)
		elf_emitfnfin(fn->name, out);
	ehfnend(fn, out);
}
