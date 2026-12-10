#include "all.h"
#include <ctype.h>
#include <stdarg.h>

enum {
	Ksb = 4, /* matches Oarg/Opar/Jret */
	Kub,
	Ksh,
	Kuh,
	Kc,
	K0,

	Ke = -2, /* erroneous mode */
};

Op optab[NOp] = {
#undef F
#define F(cf, hi, id, co, as, im, ic, lg, cv, pn) \
	.canfold = cf, \
	.hasid = hi, .idval = id, \
	.commutes = co, .assoc = as, \
	.idemp = im, \
	.cmpeqwl = ic, .cmplgtewl = lg, .eqval = cv, \
	.pinned = pn
#define O(op, k, flags) [O##op]={.name = #op, .argcls = k, flags},
	#include "ops.h"
#undef F
};

typedef enum {
	PXXX,
	PLbl,
	PPhi,
	PIns,
	PEnd,
} PState;

enum Token {
	Txxx = 0,

	/* aliases */
	Tloadw = NPubOp,
	Tloadl,
	Tloads,
	Tloadd,
	Talloc1,
	Talloc2,

	Tblit,
	Tcall,
	Tenv,
	Tphi,
	Tjmp,
	Tjnz,
	Tjtab,
	Tehtype,
	Tehpad,
	Tehunwind,
	Tehnoexc,
	Tehspec,
	Tehspecpad,
	Tehnothrow,
	Tret,
	Thlt,
	Texport,
	Tthread,
	Textern,
	Tcommon,
	Tfunc,
	Ttype,
	Tdata,
	Tsection,
	Talign,
	Tdbgfile,
	Tl,
	Tw,
	Tsh,
	Tuh,
	Th,
	Tsb,
	Tub,
	Tb,
	Td,
	Ts,
	Tz,

	Tint,
	Tflts,
	Tfltd,
	Ttmp,
	Tlbl,
	Tglo,
	Ttyp,
	Tstr,

	Tplus,
	Teq,
	Tcomma,
	Tlparen,
	Trparen,
	Tlbrace,
	Trbrace,
	Tnl,
	Tdots,
	Teof,

	Ntok
};

static char *kwmap[Ntok] = {
	[Tloadw] = "loadw",
	[Tloadl] = "loadl",
	[Tloads] = "loads",
	[Tloadd] = "loadd",
	[Talloc1] = "alloc1",
	[Talloc2] = "alloc2",
	[Tblit] = "blit",
	[Tcall] = "call",
	[Tenv] = "env",
	[Tphi] = "phi",
	[Tjmp] = "jmp",
	[Tjnz] = "jnz",
	[Tjtab] = "jtab",
	[Tehtype] = "ehtype",
	[Tehpad] = "ehpad",
	[Tehunwind] = "ehunwind",
	[Tehnoexc] = "ehnoexcept",
	[Tehspec] = "ehspec",
	[Tehspecpad] = "ehspecpad",
	[Tehnothrow] = "ehnothrow",
	[Tret] = "ret",
	[Thlt] = "hlt",
	[Texport] = "export",
	[Tthread] = "thread",
	[Textern] = "extern",
	[Tcommon] = "common",
	[Tfunc] = "function",
	[Ttype] = "type",
	[Tdata] = "data",
	[Tsection] = "section",
	[Talign] = "align",
	[Tdbgfile] = "dbgfile",
	[Tsb] = "sb",
	[Tub] = "ub",
	[Tsh] = "sh",
	[Tuh] = "uh",
	[Tb] = "b",
	[Th] = "h",
	[Tw] = "w",
	[Tl] = "l",
	[Ts] = "s",
	[Td] = "d",
	[Tz] = "z",
	[Tdots] = "...",
};

enum {
	NPred = 63,

	TMask = 255, /* initial size of the temps hash */
	BMask = 255, /* initial size of the blocks hash */

	K = 1386979559, /* collision free for the keywords, with ehtype/ehpad/ehunwind/ehnoexcept/ehspec/ehnothrow (nfcxx) */
	M = 22,
};

static uchar lexh[1 << (32-M)];
static uchar idch[256]; /* the characters of a name, after its first */
static FILE *inf;
static uchar ibuf[1 << 16]; /* the input, read a buffer at a time */
static uchar *ip, *ie;
static int ieof;
static char *inpath;
static int thead;
static struct {
	char chr;
	double fltd;
	float flts;
	int64_t num;
	char *str;
	ulong len;     /* of str */
	uint32_t hash; /* of str, hash() */
} tokval;
static ulong tokcap;
static int lnum;

/* The temps and blocks of the function, by name: open addressing.
 * An entry belongs to the function being parsed only if its gen is
 * hgen, so that a new function starts with empty tables without
 * clearing them.
 */
typedef struct {
	uint gen;
	uint32_t hash;
	int t;
} THash;
typedef struct {
	uint gen;
	uint32_t hash;
	Blk *b;
} BHash;
static uint hgen;

static Fn *curf;
static THash *tmph;
static uint tmphcap;
static Phi **plink;
static Blk *curb;
static Blk **blink;
static BHash *blkh;
static uint blkhcap;
static int nblk;
static int rcls;
static uint ntyp;

void
err(char *s, ...)
{
	va_list ap;

	va_start(ap, s);
	fprintf(stderr, "qbe:%s:%d: ", inpath, lnum);
	vfprintf(stderr, s, ap);
	fprintf(stderr, "\n");
	va_end(ap);
	exit(1);
}

static void
lexinit()
{
	static int done;
	int i;
	long h;

	if (done)
		return;
	for (i=0; i<NPubOp; ++i)
		if (optab[i].name)
			kwmap[i] = optab[i].name;
	assert(Ntok <= UCHAR_MAX);
	for (i=0; i<Ntok; ++i)
		if (kwmap[i]) {
			h = hash(kwmap[i])*K >> M;
			assert(lexh[h] == Txxx);
			lexh[h] = i;
		}
	for (i=0; i<256; i++)
		idch[i] = ('a' <= i && i <= 'z') || ('A' <= i && i <= 'Z')
			|| ('0' <= i && i <= '9') || i == '$' || i == '.' || i == '_';
	done = 1;
}

static int
refill()
{
	size_t n;

	if (ieof)
		return EOF;
	n = fread(ibuf, 1, sizeof ibuf, inf);
	if (n == 0) {
		ieof = 1;
		return EOF;
	}
	ip = ibuf;
	ie = ibuf + n;
	return *ip++;
}

/* getc and ungetc of the input; only the character just read
 * is ever put back
 */
static inline int
getch()
{
	return ip < ie ? *ip++ : refill();
}

static inline void
ungetch(int c)
{
	if (c != EOF)
		ip--;
}

static int
isdig(int c)
{
	return '0' <= c && c <= '9';
}

static int
isalph(int c)
{
	return ('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z');
}

/* a float after s_ or d_, as fscanf's %f and %lf read it */
static int
getflt(int dbl)
{
	char buf[128], *end;
	int c, i;

	c = getch();
	if (c != '_') {
		ungetch(c);
		return 0;
	}
	do
		c = getch();
	while (isspace(c));
	i = 0;
	while (isalph(c) || isdig(c) || c == '.'
	|| ((c == '+' || c == '-')
	   && (i == 0 || strchr("eEpP", buf[i-1])))) {
		if (i == sizeof buf - 1)
			err("invalid floating point constant");
		buf[i++] = c;
		c = getch();
	}
	ungetch(c);
	buf[i] = 0;
	if (dbl)
		tokval.fltd = strtod(buf, &end);
	else
		tokval.flts = strtof(buf, &end);
	if (i == 0 || *end)
		err("invalid floating point constant %s", buf);
	return 1;
}

static int64_t
getint()
{
	uint64_t n;
	int c, m;

	n = 0;
	c = getch();
	m = (c == '-');
	if (m) {
		c = getch();
		if (!isdig(c))
			err("integer expected");
	}
	do {
		n = 10*n + (c - '0');
		c = getch();
	} while (isdig(c));
	ungetch(c);
	if (m)
		n = 1 + ~n;
	return *(int64_t *)&n;
}

static void
tokput(ulong i, int c)
{
	if (i+2 > tokcap) {
		tokcap = 2 * (i+2);
		vgrow(&tokval.str, tokcap);
	}
	tokval.str[i] = c;
}

static int
lex()
{
	int c, esc;
	uchar *p;
	int t;
	ulong i;
	uint32_t h;

	do
		c = getch();
	while (c == ' ' || c == '\t');
	t = Txxx;
	tokval.chr = c;
	switch (c) {
	case EOF:
		return Teof;
	case ',':
		return Tcomma;
	case '(':
		return Tlparen;
	case ')':
		return Trparen;
	case '{':
		return Tlbrace;
	case '}':
		return Trbrace;
	case '=':
		return Teq;
	case '+':
		return Tplus;
	case 's':
		if (!getflt(0))
			break;
		return Tflts;
	case 'd':
		if (!getflt(1))
			break;
		return Tfltd;
	case '%':
		t = Ttmp;
		c = getch();
		goto Alpha;
	case '@':
		t = Tlbl;
		c = getch();
		goto Alpha;
	case '$':
		t = Tglo;
		if ((c = getch()) == '"')
			goto Quoted;
		goto Alpha;
	case ':':
		t = Ttyp;
		c = getch();
		goto Alpha;
	case '#':
		while ((c=getch()) != '\n' && c != EOF)
			;
		/* fall through */
	case '\n':
		lnum++;
		return Tnl;
	}
	if (isdig(c) || c == '-') {
		ungetch(c);
		tokval.num = getint();
		return Tint;
	}
	if (c == '"') {
		t = Tstr;
	Quoted:
		/* c is ip[-1]: the string in the buffer, when it ends there */
		esc = 0;
		h = (char)c;
		for (p=ip; p<ie; p++) {
			h = (char)*p + 17*h;
			if (*p == '"' && !esc)
				break;
			esc = (*p == '\\' && !esc);
		}
		if (p < ie && ip > ibuf && ip[-1] == c) {
			ip--;
			p++;
			goto Copy;
		}
		tokput(0, c);
		h = (char)c;
		esc = 0;
		for (i=1;; i++) {
			c = getch();
			if (c == EOF)
				err("unterminated string");
			tokput(i, c);
			h = (char)c + 17*h;
			if (c == '"' && !esc) {
				tokval.str[i+1] = 0;
				tokval.len = i+1;
				tokval.hash = h;
				return t;
			}
			esc = (c == '\\' && !esc);
		}
	}
Alpha:
	if (!isalph(c) && c != '.' && c != '_')
		err("invalid character %c (%d)", c, c);
	/* c is ip[-1]: the name in the buffer, when it ends there */
	for (h=c, p=ip; p<ie && idch[*p]; p++)
		h = *p + 17*h;
	/* c may not be ip[-1]: getflt read past it and put back only
	 * its own character ('s' or 'd' last in a buffer, then a refill)
	 */
	if (p < ie && ip > ibuf && ip[-1] == c) {
		ip--;
	Copy:
		i = p - ip;
		if (i+1 > tokcap) {
			tokcap = 2 * (i+1);
			vgrow(&tokval.str, tokcap);
		}
		memcpy(tokval.str, ip, i);
		ip = p;
		tokval.str[i] = 0;
		tokval.len = i;
		tokval.hash = h;
		if (t != Txxx)
			return t;
		goto Kw;
	}
	i = 0;
	h = 0;
	do {
		tokput(i++, c);
		h = c + 17*h;
		c = getch();
	} while (c != EOF && idch[c]);
	tokval.str[i] = 0;
	tokval.len = i;
	tokval.hash = h;
	ungetch(c);
	if (t != Txxx) {
		return t;
	}
Kw:
	t = lexh[h*K >> M];
	if (t == Txxx || strcmp(kwmap[t], tokval.str) != 0) {
		err("unknown keyword %s", tokval.str);
		return Txxx;
	}
	return t;
}

/* a copy of the token's string */
static char *
tokdup(Pool pool)
{
	char *s;

	s = (pool == PFn ? alloc : emalloc)(tokval.len + 1);
	memcpy(s, tokval.str, tokval.len + 1);
	return s;
}

static int
peek()
{
	if (thead == Txxx)
		thead = lex();
	return thead;
}

static int
next()
{
	int t;

	t = peek();
	thead = Txxx;
	return t;
}

static int
nextnl()
{
	int t;

	while ((t = next()) == Tnl)
		;
	return t;
}

static void
expect(int t)
{
	static char *ttoa[] = {
		[Tlbl] = "label",
		[Tcomma] = ",",
		[Teq] = "=",
		[Tnl] = "newline",
		[Tlparen] = "(",
		[Trparen] = ")",
		[Tlbrace] = "{",
		[Trbrace] = "}",
		[Teof] = 0,
	};
	char buf[128], *s1, *s2;
	int t1;

	t1 = next();
	if (t == t1)
		return;
	s1 = ttoa[t] ? ttoa[t] : "??";
	s2 = ttoa[t1] ? ttoa[t1] : "??";
	sprintf(buf, "%s expected, got %s instead", s1, s2);
	err(buf);
}

static Ref
tmpref()
{
	THash *e;
	uint i, m;
	uint32_t h;
	int t;

	if (tmphcap/2 <= (uint)(curf->ntmp-Tmp0)) {
		free(tmph);
		tmphcap = tmphcap ? tmphcap*2 : TMask+1;
		tmph = emalloc(tmphcap * sizeof tmph[0]);
		m = tmphcap-1;
		for (t=Tmp0; t<curf->ntmp; t++) {
			h = hash(curf->tmp[t].name);
			for (i=h&m; tmph[i].gen==hgen; i=(i+1)&m)
				;
			tmph[i] = (THash){hgen, h, t};
		}
	}
	m = tmphcap-1;
	h = tokval.hash;
	for (i=h&m;; i=(i+1)&m) {
		e = &tmph[i];
		if (e->gen != hgen)
			break;
		if (e->hash == h
		&& strcmp(curf->tmp[e->t].name, tokval.str) == 0)
			return TMP(e->t);
	}
	t = curf->ntmp;
	*e = (THash){hgen, h, t};
	newtmp(0, Kx, curf);
	curf->tmp[t].name = tokdup(PFn);
	return TMP(t);
}

static Ref
parseref()
{
	Con c;
	int tok;

	memset(&c, 0, sizeof c);
	switch ((tok = next())) {
	case Ttmp:
		return tmpref();
	case Tint:
		c.type = CBits;
		c.bits.i = tokval.num;
		break;
	case Tflts:
		c.type = CBits;
		c.bits.s = tokval.flts;
		c.flt = 1;
		break;
	case Tfltd:
		c.type = CBits;
		c.bits.d = tokval.fltd;
		c.flt = 2;
		break;
	default:
		for (;; tok=next()) {
			switch (tok) {
			case Textern:
				c.sym.type |= SExt;
				continue;
			case Tthread:
				c.sym.type |= SThr;
				continue;
			}
			break;
		}
		/* local exec cannot go in a shared object: with -p,
		 * a thread-local symbol of this file is reached by
		 * initial exec, as an extern one */
		if (pic && (c.sym.type & SThr))
			c.sym.type |= SExt;
		if (tok != Tglo)
			return R;
		/* fall through */
	case Tglo:
		c.type = CAddr;
		c.sym.id = intern(tokval.str);
		break;
	}
	return newcon(&c, curf);
}

static int
findtyp(int i)
{
	while (--i >= 0)
		if (strcmp(tokval.str, typ[i].name) == 0)
			return i;
	err("undefined type :%s", tokval.str);
}

static int
parsecls(int *tyn)
{
	switch (next()) {
	default:
		err("invalid class specifier");
	case Ttyp:
		*tyn = findtyp(ntyp);
		return Kc;
	case Tsb:
		return Ksb;
	case Tub:
		return Kub;
	case Tsh:
		return Ksh;
	case Tuh:
		return Kuh;
	case Tw:
		return Kw;
	case Tl:
		return Kl;
	case Ts:
		return Ks;
	case Td:
		return Kd;
	}
}

static int
parserefl(int arg)
{
	int k, ty, env, hasenv, vararg;
	Ref r;

	hasenv = 0;
	vararg = 0;
	expect(Tlparen);
	while (peek() != Trparen) {
		if (curi - insb >= NIns)
			err("too many instructions");
		if (!arg && vararg)
			err("no parameters allowed after '...'");
		switch (peek()) {
		case Tdots:
			if (vararg)
				err("only one '...' allowed");
			vararg = 1;
			if (arg) {
				*curi = (Ins){.op = Oargv};
				curi++;
			}
			next();
			goto Next;
		case Tenv:
			if (hasenv)
				err("only one environment allowed");
			hasenv = 1;
			env = 1;
			next();
			if (T.ptr32 && strcmp(T.name, "csky") != 0)
				err("environment arguments are not supported on %s", T.name);
			k = T.ptr32 ? Kw : Kl;
			break;
		default:
			env = 0;
			k = parsecls(&ty);
			break;
		}
		r = parseref();
		if (req(r, R))
			err("invalid argument");
		if (!arg && rtype(r) != RTmp)
			err("invalid function parameter");
		if (env)
			if (arg)
				*curi = (Ins){Oarge, k, R, {r}};
			else
				*curi = (Ins){Opare, k, r, {R}};
		else if (k == Kc)
			if (arg)
				*curi = (Ins){Oargc, Kptr, R, {TYPE(ty), r}};
			else
				*curi = (Ins){Oparc, Kptr, r, {TYPE(ty)}};
		else if (k >= Ksb)
			if (arg)
				*curi = (Ins){Oargsb+(k-Ksb), Kw, R, {r}};
			else
				*curi = (Ins){Oparsb+(k-Ksb), Kw, r, {R}};
		else
			if (arg)
				*curi = (Ins){Oarg, k, R, {r}};
			else
				*curi = (Ins){Opar, k, r, {R}};
		curi++;
	Next:
		if (peek() == Trparen)
			break;
		expect(Tcomma);
	}
	expect(Trparen);
	return vararg;
}

static Blk *
findblk()
{
	BHash *e, *old;
	Blk *b;
	uint i, m, n, cap;
	uint32_t h;

	if (blkhcap/2 <= (uint)nblk) {
		old = blkh;
		cap = blkhcap;
		blkhcap = blkhcap ? blkhcap*2 : BMask+1;
		blkh = emalloc(blkhcap * sizeof blkh[0]);
		m = blkhcap-1;
		for (n=0; n<cap; n++)
			if (old[n].gen == hgen) {
				for (i=old[n].hash&m; blkh[i].gen==hgen; i=(i+1)&m)
					;
				blkh[i] = old[n];
			}
		free(old);
	}
	m = blkhcap-1;
	h = tokval.hash;
	for (i=h&m;; i=(i+1)&m) {
		e = &blkh[i];
		if (e->gen != hgen)
			break;
		if (e->hash == h && strcmp(e->b->name, tokval.str) == 0)
			return e->b;
	}
	b = newblk();
	b->id = nblk++;
	b->name = tokdup(PFn);
	*e = (BHash){hgen, h, b};
	return b;
}

static void
closeblk()
{
	idup(curb, insb, curi-insb);
	blink = &curb->link;
	curi = insb;
}

static PState
parseline(PState ps)
{
	Ref arg[NPred];
	Blk *blk[NPred];
	Phi *phi;
	Ref r;
	Blk *b;
	Con *c;
	int t, op, i, k, ty;

	arg[0] = arg[1] = arg[2] = R; /* the others are set before use */
	t = nextnl();
	if (ps == PLbl && t != Tlbl && t != Trbrace)
		err("label or } expected");
	switch (t) {
	case Ttmp:
		r = tmpref();
		expect(Teq);
		k = parsecls(&ty);
		op = next();
		break;
	default:
		if (isstore(t)) {
		case Tblit:
		case Tcall:
		case Ovastart:
			/* operations without result */
			r = R;
			k = Kw;
			op = t;
			break;
		}
		err("label, instruction or jump expected");
	case Trbrace:
		return PEnd;
	/* Exception tables (nfcxx; emit.c, all.h Blk.ehmode):
	     ehtype ID $sym | ehtype ID 0   type ID (1-based) of the function's catch clauses: a typeinfo, 0 for catch (...)
	     ehnoexcept                     an exception that leaves a call without a landing pad calls std::terminate
	     ehspec ID...                   a dynamic exception specification (C++14 throw(T...)): the types it allows;
	                                    every landing pad's action chain ends with its filter (a negative selector)
	     ehpad CLEANUP ID...            this block is a landing pad: its action chain in order, and 1 when it also runs
	                                    cleanups (it is entered even when no clause matches). An ID is a catch clause's type
	                                    id, or -K: the filter of the pad's list K (ehspecpad) at that place of the chain
	     ehunwind @pad | ehunwind 0     the calls of this block unwind to @pad, or call std::terminate (0)
	     ehspecpad @pad K ID...         list K (from 1) of the landing pad's own dynamic exception specifications (a copy of a
	                                    callee with one, scripts/pathb-ir-opt.rb): its filter is the pad's -K entry. A pad with
	                                    lists has no function's ehspec filter at the end of its chain
	     ehnothrow $sym...              these callees let no exception out: their calls need no call site entry */
	case Tehtype:
		if (next() != Tint || tokval.num < 1)
			err("type id expected");
		i = tokval.num;
		if (!curf->ehty)
			curf->ehty = vnew(0, sizeof curf->ehty[0], PFn);
		if ((uint)i >= curf->nehty) {
			vgrow(&curf->ehty, i + 1);
			for (uint n=curf->nehty; n<=(uint)i; n++)
				curf->ehty[n] = 0;
			curf->nehty = i + 1;
		}
		t = next();
		if (t == Tglo)
			curf->ehty[i] = tokdup(PFn);
		else if (t != Tint || tokval.num != 0)
			err("typeinfo symbol or 0 expected");
		curf->ehtab = 1;
		expect(Tnl);
		return PIns;
	case Tehspec:
		if (!curf->ehspec)
			curf->ehspec = vnew(0, sizeof curf->ehspec[0], PFn);
		while (peek() == Tint) {
			next();
			if (tokval.num < 1)
				err("type id expected");
			vgrow(&curf->ehspec, ++curf->nehspec);
			curf->ehspec[curf->nehspec-1] = tokval.num;
		}
		if (!curf->nehspec)
			err("type id expected");
		curf->ehtab = 1;
		expect(Tnl);
		return PIns;
	case Tehspecpad: {
		int k;
		struct ehlist *l;
		if (next() != Tlbl)
			err("landing pad expected");
		b = findblk();
		if (next() != Tint || tokval.num < 1)
			err("ehspecpad: the list's number (1 or more) expected");
		k = tokval.num;
		if (!b->ehspecs)
			b->ehspecs = vnew(0, sizeof b->ehspecs[0], PFn);
		if ((uint)k > b->nehspecs) {
			vgrow(&b->ehspecs, k);
			for (uint n=b->nehspecs; n<(uint)k; n++)
				b->ehspecs[n] = (struct ehlist){0};
			b->nehspecs = k;
		}
		l = &b->ehspecs[k-1];
		if (l->ids)
			err("@%s: ehspecpad %d given twice", b->name, k);
		l->ids = vnew(0, sizeof l->ids[0], PFn);
		while (peek() == Tint) {
			next();
			if (tokval.num < 1)
				err("type id expected");
			vgrow(&l->ids, ++l->n);
			l->ids[l->n-1] = tokval.num;
		}
		curf->ehtab = 1;
		expect(Tnl);
		return PIns;
	}
	case Tehnothrow:
		if (!curf->ehnothrow)
			curf->ehnothrow = vnew(0, sizeof curf->ehnothrow[0], PFn);
		while (peek() == Tglo) {
			next();
			vgrow(&curf->ehnothrow, ++curf->nehnothrow);
			curf->ehnothrow[curf->nehnothrow-1] = intern(tokval.str);
		}
		expect(Tnl);
		return PIns;
	case Tehnoexc:
		curf->ehnoexc = 1;
		curf->ehtab = 1;
		expect(Tnl);
		return PIns;
	case Tehpad:
		if (curb == curf->start)
			err("the start block cannot be a landing pad");
		if (next() != Tint || (tokval.num != 0 && tokval.num != 1))
			err("cleanup flag (0 or 1) expected");
		curb->ehpad = 1;
		curb->ehclean = tokval.num;
		curb->ehmode = EhTerm;   /* a call of the pad (a destructor) that throws calls std::terminate */
		curb->ehact = vnew(0, sizeof curb->ehact[0], PFn);
		while (peek() == Tint) {
			next();
			if (tokval.num == 0)
				err("type id or -K (the filter of ehspecpad K) expected");
			vgrow(&curb->ehact, ++curb->nehact);
			curb->ehact[curb->nehact-1] = tokval.num;
		}
		curf->ehtab = 1;
		expect(Tnl);
		return PIns;
	case Tehunwind:
		t = next();
		if (t == Tlbl) {
			curb->ehlp = findblk();
			curb->ehmode = EhPad;
		} else if (t == Tint && tokval.num == 0) {
			curb->ehlp = 0;
			curb->ehmode = EhTerm;
		} else
			err("landing pad or 0 expected");
		curf->ehtab = 1;
		expect(Tnl);
		return PIns;
	case Tlbl:
		b = findblk();
		if (curb && curb->jmp.type == Jxxx) {
			closeblk();
			curb->jmp.type = Jjmp;
			curb->s1 = b;
		}
		if (b->jmp.type != Jxxx)
			err("multiple definitions of block @%s", b->name);
		*blink = b;
		curb = b;
		plink = &curb->phi;
		expect(Tnl);
		return PPhi;
	case Tret:
		curb->jmp.type = Jretw + rcls;
		if (peek() == Tnl)
			curb->jmp.type = Jret0;
		else if (rcls != K0) {
			r = parseref();
			if (req(r, R))
				err("invalid return value");
			curb->jmp.arg = r;
		}
		goto Close;
	case Tjmp:
		curb->jmp.type = Jjmp;
		goto Jump;
	case Tjtab:
		/* jtab %index, @default, @target0, @target1, ...: an index below the count selects its target (nfcxx) */
		curb->jmp.type = Jjtab;
		r = parseref();
		if (req(r, R))
			err("invalid argument for jtab jump");
		curb->jmp.arg = r;
		expect(Tcomma);
		expect(Tlbl);
		curb->s1 = findblk();
		if (curb->s1 == curf->start)
			err("invalid jump to the start block");
		while (peek() == Tcomma) {
			next();
			expect(Tlbl);
			b = findblk();
			if (b == curf->start || b == curb->s1)
				err("invalid jtab target");
			for (uint n=0; n<curb->ntab; n++)
				if (curb->tab[n] == b)
					err("repeated jtab target");
			vgrow(&curb->tab, ++curb->ntab);
			curb->tab[curb->ntab-1] = b;
		}
		if (curb->ntab == 0)
			err("jtab without a table");
		goto Close;
	case Tjnz:
		curb->jmp.type = Jjnz;
		r = parseref();
		if (req(r, R))
			err("invalid argument for jnz jump");
		curb->jmp.arg = r;
		expect(Tcomma);
	Jump:
		expect(Tlbl);
		curb->s1 = findblk();
		if (curb->jmp.type != Jjmp) {
			expect(Tcomma);
			expect(Tlbl);
			curb->s2 = findblk();
		}
		if (curb->s1 == curf->start || curb->s2 == curf->start)
			err("invalid jump to the start block");
		goto Close;
	case Thlt:
		curb->jmp.type = Jhlt;
	Close:
		expect(Tnl);
		closeblk();
		return PLbl;
	case Odbgloc:
		op = t;
		k = Kw;
		r = R;
		expect(Tint);
		arg[0] = INT(tokval.num);
		if (arg[0].val != tokval.num)
			err("line number too big");
		if (peek() == Tcomma) {
			next();
			expect(Tint);
			arg[1] = INT(tokval.num);
			if (arg[1].val != tokval.num)
				err("column number too big");
		} else
			arg[1] = INT(0);
		goto Ins;
	}
	if (op == Tcall) {
		curf->leaf = 0;
		arg[0] = parseref();
		parserefl(1);
		op = Ocall;
		expect(Tnl);
		if (k == Kc) {
			k = Kptr;
			arg[1] = TYPE(ty);
		}
		if (k >= Ksb)
			k = Kw;
		goto Ins;
	}
	if (op == Tloadw)
		op = Oloadsw;
	if (op >= Tloadl && op <= Tloadd)
		op = Oload;
	if (op == Talloc1 || op == Talloc2)
		op = Oalloc;
	if (isalloc(op) && k != Kptr)
		err("alloc result must be of class %c (a pointer)", "wl"[Kptr]);
	if (op == Ovastart && !curf->vararg)
		err("cannot use vastart in non-variadic function");
	if (k >= Ksb)
		err("size class must be w, l, s, or d");
	i = 0;
	if (peek() != Tnl)
		for (;;) {
			if (i == NPred)
				err("too many arguments");
			if (op == Tphi) {
				expect(Tlbl);
				blk[i] = findblk();
			}
			arg[i] = parseref();
			if (req(arg[i], R))
				err("invalid instruction argument");
			i++;
			t = peek();
			if (t == Tnl)
				break;
			if (t != Tcomma)
				err(", or end of line expected");
			next();
		}
	next();
	switch (op) {
	case Tphi:
		if (ps != PPhi || curb == curf->start)
			err("unexpected phi instruction");
		phi = alloc(sizeof *phi);
		phi->to = r;
		phi->cls = k;
		phi->arg = vnew(i, sizeof arg[0], PFn);
		memcpy(phi->arg, arg, i * sizeof arg[0]);
		phi->blk = vnew(i, sizeof blk[0], PFn);
		memcpy(phi->blk, blk, i * sizeof blk[0]);
		phi->narg = i;
		*plink = phi;
		plink = &phi->link;
		return PPhi;
	case Tblit:
		if (curi - insb >= NIns-1)
			err("too many instructions");
		memset(curi, 0, 2 * sizeof(Ins));
		curi->op = Oblit0;
		curi->arg[0] = arg[0];
		curi->arg[1] = arg[1];
		curi++;
		if (rtype(arg[2]) != RCon)
			err("blit size must be constant");
		c = &curf->con[arg[2].val];
		r = INT(c->bits.i);
		if (c->type != CBits
		|| rsval(r) < 0
		|| rsval(r) != c->bits.i)
			err("invalid blit size");
		curi->op = Oblit1;
		curi->arg[0] = r;
		curi++;
		return PIns;
	default:
		if (op >= NPubOp)
			err("invalid instruction");
	Ins:
		if (curi - insb >= NIns)
			err("too many instructions");
		curi->op = op;
		curi->cls = k;
		curi->to = r;
		curi->arg[0] = arg[0];
		curi->arg[1] = arg[1];
		curi++;
		return PIns;
	}
}

static int
usecheck(Ref r, int k, Fn *fn)
{
	return rtype(r) != RTmp || fn->tmp[r.val].cls == k
		|| (fn->tmp[r.val].cls == Kl && k == Kw);
}

static void
typecheck(Fn *fn)
{
	Blk *b;
	Phi *p;
	Ins *i;
	uint n;
	int k;
	Tmp *t;
	Ref r;
	BSet pb[1], ppb[1];

	fillpreds(fn);
	bsinit(pb, fn->nblk);
	bsinit(ppb, fn->nblk);
	for (b=fn->start; b; b=b->link) {
		for (p=b->phi; p; p=p->link)
			fn->tmp[p->to.val].cls = p->cls;
		for (i=b->ins; i<&b->ins[b->nins]; i++)
			if (rtype(i->to) == RTmp) {
				t = &fn->tmp[i->to.val];
				if (clsmerge(&t->cls, i->cls))
					err("temporary %%%s is assigned with"
						" multiple types", t->name);
			}
	}
	for (b=fn->start; b; b=b->link) {
		bszero(pb);
		for (n=0; n<b->npred; n++)
			bsset(pb, b->pred[n]->id);
		for (p=b->phi; p; p=p->link) {
			bszero(ppb);
			t = &fn->tmp[p->to.val];
			for (n=0; n<p->narg; n++) {
				k = t->cls;
				if (bshas(ppb, p->blk[n]->id))
					err("multiple entries for @%s in phi %%%s",
						p->blk[n]->name, t->name);
				if (!usecheck(p->arg[n], k, fn))
					err("invalid type for operand %%%s in phi %%%s",
						fn->tmp[p->arg[n].val].name, t->name);
				bsset(ppb, p->blk[n]->id);
			}
			if (!bsequal(pb, ppb))
				err("predecessors not matched in phi %%%s", t->name);
		}
		for (i=b->ins; i<&b->ins[b->nins]; i++)
			for (n=0; n<2; n++) {
				/* the exception and the selector are pointer
				 * wide */
				k = argcls(i, n);
				if ((i->op == Oehptr || i->op == Oehsel
				 || i->op == Oarge || i->op == Opare)
				&& i->cls != Kptr)
					k = Ke;
				r = i->arg[n];
				t = &fn->tmp[r.val];
				if (k == Ke)
					err("invalid instruction type in %s",
						optab[i->op].name);
				if (rtype(r) == RType)
					continue;
				if (rtype(r) != -1 && k == Kx)
					err("no %s operand expected in %s",
						n == 1 ? "second" : "first",
						optab[i->op].name);
				if (rtype(r) == -1 && k != Kx)
					err("missing %s operand in %s",
						n == 1 ? "second" : "first",
						optab[i->op].name);
				if (!usecheck(r, k, fn))
					err("invalid type for %s operand %%%s in %s",
						n == 1 ? "second" : "first",
						t->name, optab[i->op].name);
			}
		r = b->jmp.arg;
		if (isret(b->jmp.type)) {
			if (b->jmp.type == Jretc)
				k = Kptr;
			else if (b->jmp.type >= Jretsb)
				k = Kw;
			else
				k = b->jmp.type - Jretw;
			if (!usecheck(r, k, fn))
				goto JErr;
		}
		if (b->jmp.type == Jjnz && !usecheck(r, Kw, fn))
		JErr:
			err("invalid type for jump argument %%%s in block @%s",
				fn->tmp[r.val].name, b->name);
		if (b->s1 && b->s1->jmp.type == Jxxx)
			err("block @%s is used undefined", b->s1->name);
		if (b->s2 && b->s2->jmp.type == Jxxx)
			err("block @%s is used undefined", b->s2->name);
	}
}

static Fn *
parsefn(Lnk *lnk)
{
	Blk *b;
	int i;
	PState ps;

	curb = 0;
	nblk = 0;
	curi = insb;
	if (++hgen == 0) {
		/* the generations wrapped around */
		if (tmph)
			memset(tmph, 0, tmphcap * sizeof tmph[0]);
		if (blkh)
			memset(blkh, 0, blkhcap * sizeof blkh[0]);
		hgen = 1;
	}
	curf = alloc(sizeof *curf);
	curf->ncon = 2;
	/* the registers' temps, as newtmp() makes them (vnew zeroes) */
	curf->tmp = vnew(2*Tmp0, sizeof curf->tmp[0], PFn);
	curf->con = vnew(curf->ncon, sizeof curf->con[0], PFn);
	for (i=0; i<Tmp0; ++i) {
		if (T.fpr0 <= i && i < T.fpr0 + T.nfpr)
			curf->tmp[i].cls = Kd;
		else
			curf->tmp[i].cls = Kptr;
		curf->tmp[i].slot = -1;
		curf->tmp[i].nuse = +1;
		curf->tmp[i].ndef = +1;
	}
	curf->ntmp = Tmp0;
	curf->con[0].type = CBits;
	curf->con[0].bits.i = 0xdeaddead;  /* UNDEF */
	curf->con[1].type = CBits;
	curf->lnk = *lnk;
	curf->leaf = 1;
	blink = &curf->start;
	curf->retty = Kx;
	if (peek() != Tglo)
		rcls = parsecls(&curf->retty);
	else
		rcls = K0;
	if (next() != Tglo)
		err("function name expected");
	curf->name = tokdup(PFn);
	curf->vararg = parserefl(0);
	if (nextnl() != Tlbrace)
		err("function body must start with {");
	ps = PLbl;
	do
		ps = parseline(ps);
	while (ps != PEnd);
	if (!curb)
		err("empty function");
	if (curb->jmp.type == Jxxx)
		err("last block misses jump");
	curf->mem = vnew(0, sizeof curf->mem[0], PFn);
	curf->nmem = 0;
	curf->nblk = nblk;
	curf->rpo = vnew(nblk, sizeof curf->rpo[0], PFn);
	curf->eh_lp = 0;
	for (b=curf->start; b; b=b->link) {
		b->dlink = 0; /* as newblk() made it */
		if (strcmp(b->name, "eh.lp") == 0) {
			if (curf->eh_lp)
				err("multiple landing pads in @%s", curf->name);
			curf->eh_lp = b;
		}
	}
	/* the exception tables' landing pads: entered only by the unwinder (no jump reaches one) */
	curf->ehpads = vnew(0, sizeof curf->ehpads[0], PFn);
	curf->nehpad = 0;
	if (curf->ehtab && curf->eh_lp)
		err("@%s: eh.lp and exception table directives together", curf->name);
	for (uint n=0; n<curf->nehspec; n++)
		if ((uint)curf->ehspec[n] >= curf->nehty)
			err("ehspec: unknown type id %d", curf->ehspec[n]);
	for (b=curf->start; b; b=b->link) {
		if (b->nehspecs && !b->ehpad)
			err("@%s has an ehspecpad list, but is not a landing pad", b->name);
		for (uint n=0; n<b->nehspecs; n++) {
			if (!b->ehspecs[n].ids)
				err("@%s: ehspecpad %u missing (lists are numbered from 1)", b->name, n+1);
			for (uint t=0; t<b->ehspecs[n].n; t++)
				if ((uint)b->ehspecs[n].ids[t] >= curf->nehty)
					err("@%s: ehspecpad: unknown type id %d", b->name, b->ehspecs[n].ids[t]);
		}
	}
	for (b=curf->start; b; b=b->link) {
		if (b->ehpad) {
			vgrow(&curf->ehpads, ++curf->nehpad);
			curf->ehpads[curf->nehpad-1] = b;
			for (uint n=0; n<b->nehact; n++) {
				if (b->ehact[n] < 0) {   /* the filter of list -ehact[n] */
					if ((uint)-b->ehact[n] > b->nehspecs)
						err("@%s: ehspecpad %d unknown", b->name, -b->ehact[n]);
				} else if ((uint)b->ehact[n] >= curf->nehty)
					err("@%s: unknown type id %d", b->name, b->ehact[n]);
			}
		}
		if (b->ehmode == EhPad && !b->ehlp->ehpad)
			err("@%s unwinds to @%s, which is not a landing pad", b->name, b->ehlp->name);
	}
	for (b=curf->start; b; b=b->link) {
		if ((b->s1 && b->s1->ehpad) || (b->s2 && b->s2->ehpad))
			err("@%s jumps to a landing pad", b->name);
		for (uint n=0; n<b->ntab; n++)
			if (b->tab[n]->ehpad)
				err("@%s jumps to a landing pad", b->name);
	}
	typecheck(curf);
	return curf;
}

static void
parsefields(Field *fld, Typ *ty, int t)
{
	Typ *ty1;
	int n, c, a, al, type;
	uint64_t sz, s;

	n = 0;
	sz = 0;
	/* an empty struct has no alignment yet (-1): 1 << -1 below is undefined */
	al = ty->align < 0 ? 0 : ty->align;
	while (t != Trbrace) {
		ty1 = 0;
		switch (t) {
		default: err("invalid type member specifier");
		case Td: type = Fd; s = 8; a = 3; break;
		case Tl: type = Fl; s = 8; a = 3; break;
		case Ts: type = Fs; s = 4; a = 2; break;
		case Tw: type = Fw; s = 4; a = 2; break;
		case Th: type = Fh; s = 2; a = 1; break;
		case Tb: type = Fb; s = 1; a = 0; break;
		case Ttyp:
			type = FTyp;
			ty1 = &typ[findtyp(ntyp-1)];
			s = ty1->size;
			a = ty1->align < 0 ? 0 : ty1->align;
			break;
		}
		if (T.align4 && a > 2)
			a = 2;
		if (a > al)
			al = a;
		a = (1 << a) - 1;
		a = ((sz + a) & ~a) - sz;
		if (a) {
			if (n < NField) {
				/* padding */
				fld[n].type = FPad;
				fld[n].len = a;
				n++;
			}
		}
		t = nextnl();
		if (t == Tint) {
			c = tokval.num;
			t = nextnl();
		} else
			c = 1;
		sz += a + c*s;
		if (type == FTyp)
			s = ty1 - typ;
		for (; c>0 && n<NField; c--, n++) {
			fld[n].type = type;
			fld[n].len = s;
		}
		if (t != Tcomma)
			break;
		t = nextnl();
	}
	if (t != Trbrace)
		err(", or } expected");
	fld[n].type = FEnd;
	a = 1 << al;
	if (sz < ty->size)
		sz = ty->size;
	ty->size = (sz + a - 1) & -a;
	ty->align = al;
}

static void
parsetyp()
{
	Typ *ty;
	int t, al;
	uint n;

	/* be careful if extending the syntax
	 * to handle nested types, any pointer
	 * held to typ[] might be invalidated!
	 */
	vgrow(&typ, ntyp+1);
	ty = &typ[ntyp++];
	ty->isdark = 0;
	ty->isunion = 0;
	ty->align = -1;
	ty->size = 0;
	if (nextnl() != Ttyp ||  nextnl() != Teq)
		err("type name and then = expected");
	ty->name = tokdup(PHeap);
	t = nextnl();
	if (t == Talign) {
		if (nextnl() != Tint)
			err("alignment expected");
		for (al=0; tokval.num /= 2; al++)
			;
		ty->align = al;
		t = nextnl();
	}
	if (t != Tlbrace)
		err("type body must start with {");
	t = nextnl();
	if (t == Tint) {
		ty->isdark = 1;
		ty->size = tokval.num;
		if (ty->align == -1)
			err("dark types need alignment");
		if (nextnl() != Trbrace)
			err("} expected");
		return;
	}
	n = 0;
	ty->fields = vnew(1, sizeof ty->fields[0], PHeap);
	if (t == Tlbrace) {
		ty->isunion = 1;
		do {
			if (t != Tlbrace)
				err("invalid union member");
			vgrow(&ty->fields, n+1);
			parsefields(ty->fields[n++], ty, nextnl());
			t = nextnl();
		} while (t != Trbrace);
	} else
		parsefields(ty->fields[n++], ty, t);
	ty->nunion = n;
}

static void
parsedatref(Dat *d)
{
	int t;

	d->isref = 1;
	d->u.ref.name = tokdup(PFn);
	d->u.ref.off = 0;
	t = peek();
	if (t == Tplus) {
		next();
		if (next() != Tint)
			err("invalid token after offset in ref");
		d->u.ref.off = tokval.num;
	}
}

static void
parsedatstr(Dat *d)
{
	d->isstr = 1;
	d->u.str = tokdup(PFn);
}

static void
parsedat(void cb(Dat *), Lnk *lnk)
{
	char *name;
	int t;
	Dat d;

	if (nextnl() != Tglo || nextnl() != Teq)
		err("data name, then = expected");
	name = tokdup(PFn);
	t = nextnl();
	lnk->align = 8;
	if (t == Talign) {
		if (nextnl() != Tint)
			err("alignment expected");
		/* up to 2^29, the largest #[repr(align)] of Rust
		 * (crossbeam's CachePadded is 128) */
		if (tokval.num <= 0 || tokval.num > (1 << 29)
		|| (tokval.num & (tokval.num-1)) != 0)
			err("invalid alignment");
		lnk->align = tokval.num;
		t = nextnl();
	}
	d.type = DStart;
	d.name = name;
	d.lnk = lnk;
	cb(&d);

	if (t != Tlbrace)
		err("expected data contents in { .. }");
	for (;;) {
		switch (nextnl()) {
		default: err("invalid size specifier %c in data", tokval.chr);
		case Trbrace: goto Done;
		case Tl: d.type = DL; break;
		case Tw: d.type = DW; break;
		case Th: d.type = DH; break;
		case Tb: d.type = DB; break;
		case Ts: d.type = DW; break;
		case Td: d.type = DL; break;
		case Tz: d.type = DZ; break;
		}
		t = nextnl();
		do {
			d.isstr = 0;
			d.isref = 0;
			memset(&d.u, 0, sizeof d.u);
			if (t == Tflts)
				d.u.flts = tokval.flts;
			else if (t == Tfltd)
				d.u.fltd = tokval.fltd;
			else if (t == Tint)
				d.u.num = tokval.num;
			else if (t == Tglo)
				parsedatref(&d);
			else if (t == Tstr)
				parsedatstr(&d);
			else
				err("constant literal expected");
			cb(&d);
			t = nextnl();
		} while (t == Tint || t == Tflts || t == Tfltd || t == Tstr || t == Tglo);
		if (t == Trbrace)
			break;
		if (t != Tcomma)
			err(", or } expected");
	}
Done:
	d.type = DEnd;
	cb(&d);
}

static int
parselnk(Lnk *lnk)
{
	int t, haslnk;

	for (haslnk=0;; haslnk=1)
		switch ((t=nextnl())) {
		case Texport:
			lnk->export = 1;
			break;
		case Tthread:
			lnk->thread = 1;
			break;
		case Tcommon:
			lnk->common = 1;
			break;
		case Tsection:
			if (lnk->sec)
				err("only one section allowed");
			if (next() != Tstr)
				err("section \"name\" expected");
			lnk->sec = tokdup(PFn);
			if (peek() == Tstr) {
				next();
				lnk->secf = tokdup(PFn);
			}
			break;
		default:
			if (t == Tfunc && lnk->thread)
				err("only data may have thread linkage");
			if (haslnk && t != Tdata && t != Tfunc)
				err("only data and function have linkage");
			return t;
		}
}

void
parse(FILE *f, char *path, void dbgfile(char *), void data(Dat *), void func(Fn *))
{
	Lnk lnk;
	uint n;

	lexinit();
	inf = f;
	ip = ie = ibuf;
	ieof = 0;
	inpath = path;
	lnum = 1;
	thead = Txxx;
	ntyp = 0;
	typ = vnew(0, sizeof typ[0], PHeap);
	tokval.str = vnew(128, 1, PHeap);
	tokcap = 128;
	for (;;) {
		lnk = (Lnk){0};
		switch (parselnk(&lnk)) {
		default:
			err("top-level definition expected");
		case Tdbgfile:
			expect(Tstr);
			dbgfile(tokval.str);
			break;
		case Tfunc:
			lnk.align = 16;
			func(parsefn(&lnk));
			break;
		case Tdata:
			parsedat(data, &lnk);
			break;
		case Ttype:
			parsetyp();
			break;
		case Teof:
			for (n=0; n<ntyp; n++) {
				free(typ[n].name);
				if (typ[n].nunion)
					vfree(typ[n].fields);
			}
			vfree(typ);
			return;
		}
	}
}

static void
printcon(Con *c, FILE *f)
{
	switch (c->type) {
	case CUndef:
		break;
	case CAddr:
		if (c->sym.type & SExt)
			fprintf(f, "extern ");
		if (c->sym.type & SThr)
			fprintf(f, "thread ");
		fprintf(f, "$%s", str(c->sym.id));
		if (c->bits.i)
			fprintf(f, "%+"PRIi64, c->bits.i);
		break;
	case CBits:
		if (c->flt == 1)
			fprintf(f, "s_%f", c->bits.s);
		else if (c->flt == 2)
			fprintf(f, "d_%lf", c->bits.d);
		else
			fprintf(f, "%"PRIi64, c->bits.i);
		break;
	}
}

void
printref(Ref r, Fn *fn, FILE *f)
{
	int i;
	Mem *m;

	switch (rtype(r)) {
	case RTmp:
		if (r.val < Tmp0)
			fprintf(f, "R%d", r.val);
		else
			fprintf(f, "%%%s", fn->tmp[r.val].name);
		break;
	case RCon:
		if (req(r, UNDEF))
			fprintf(f, "UNDEF");
		else
			printcon(&fn->con[r.val], f);
		break;
	case RSlot:
		fprintf(f, "S%d", rsval(r));
		break;
	case RCall:
		fprintf(f, "%04x", r.val);
		break;
	case RType:
		fprintf(f, ":%s", typ[r.val].name);
		break;
	case RMem:
		i = 0;
		m = &fn->mem[r.val];
		fputc('[', f);
		if (m->offset.type != CUndef) {
			printcon(&m->offset, f);
			i = 1;
		}
		if (!req(m->base, R)) {
			if (i)
				fprintf(f, " + ");
			printref(m->base, fn, f);
			i = 1;
		}
		if (!req(m->index, R)) {
			if (i)
				fprintf(f, " + ");
			fprintf(f, "%d * ", m->scale);
			printref(m->index, fn, f);
		}
		fputc(']', f);
		break;
	case RInt:
		fprintf(f, "%d", rsval(r));
		break;
	case -1:
		fprintf(f, "R");
		break;
	}
}

void
printfn(Fn *fn, FILE *f)
{
	static char ktoc[] = "wlsd";
	static char *jtoa[NJmp] = {
	#define X(j) [J##j] = #j,
		JMPS(X)
	#undef X
	};
	Blk *b;
	Phi *p;
	Ins *i;
	uint n;

	fprintf(f, "function $%s() {\n", fn->name);
	for (b=fn->start; b; b=b->link) {
		fprintf(f, "@%s\n", b->name);
		for (p=b->phi; p; p=p->link) {
			fprintf(f, "\t");
			printref(p->to, fn, f);
			fprintf(f, " =%c phi ", ktoc[p->cls]);
			assert(p->narg);
			for (n=0;; n++) {
				fprintf(f, "@%s ", p->blk[n]->name);
				printref(p->arg[n], fn, f);
				if (n == p->narg-1) {
					fprintf(f, "\n");
					break;
				} else
					fprintf(f, ", ");
			}
		}
		for (i=b->ins; i<&b->ins[b->nins]; i++) {
			fprintf(f, "\t");
			if (!req(i->to, R)) {
				printref(i->to, fn, f);
				fprintf(f, " =%c ", ktoc[i->cls]);
			}
			assert(optab[i->op].name);
			fprintf(f, "%s", optab[i->op].name);
			if (req(i->to, R))
				switch (i->op) {
				case Oarg:
				case Oswap:
				case Oxcmp:
				case Oacmp:
				case Oacmn:
				case Oafcmp:
				case Oxtest:
				case Oxdiv:
				case Oxidiv:
				case Oxmul:
					fputc(ktoc[i->cls], f);
				}
			if (!req(i->arg[0], R)) {
				fprintf(f, " ");
				printref(i->arg[0], fn, f);
			}
			if (!req(i->arg[1], R)) {
				fprintf(f, ", ");
				printref(i->arg[1], fn, f);
			}
			fprintf(f, "\n");
		}
		switch (b->jmp.type) {
		case Jret0:
		case Jretsb:
		case Jretub:
		case Jretsh:
		case Jretuh:
		case Jretw:
		case Jretl:
		case Jrets:
		case Jretd:
		case Jretc:
			fprintf(f, "\t%s", jtoa[b->jmp.type]);
			if (b->jmp.type != Jret0 || !req(b->jmp.arg, R)) {
				fprintf(f, " ");
				printref(b->jmp.arg, fn, f);
			}
			if (b->jmp.type == Jretc)
				fprintf(f, ", :%s", typ[fn->retty].name);
			fprintf(f, "\n");
			break;
		case Jhlt:
			fprintf(f, "\thlt\n");
			break;
		case Jjtab:
			fprintf(f, "\tjtab ");
			printref(b->jmp.arg, fn, f);
			fprintf(f, ", @%s", b->s1->name);
			for (uint n=0; n<b->ntab; n++)
				fprintf(f, ", @%s", b->tab[n]->name);
			fprintf(f, "\n");
			break;
		case Jjmp:
			if (b->s1 != b->link)
				fprintf(f, "\tjmp @%s\n", b->s1->name);
			break;
		default:
			fprintf(f, "\t%s ", jtoa[b->jmp.type]);
			if (b->jmp.type == Jjnz) {
				printref(b->jmp.arg, fn, f);
				fprintf(f, ", ");
			}
			assert(b->s1 && b->s2);
			fprintf(f, "@%s, @%s\n", b->s1->name, b->s2->name);
			break;
		}
	}
	fprintf(f, "}\n");
}
