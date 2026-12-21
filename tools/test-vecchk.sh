#!/bin/sh

# The check of the vector loops (vec.c, chkloop; doc/vectorize.md, "The check"): a qbe built with
# VEC_FAULT forgets the vectorizer's own distance test, so it vectorizes loops whose dependences
# run within one vector; the check must stop each of them. The regular build must compile them
# (it refuses to vectorize them) and verify every loop of test/vec-*.ssa it vectorizes.

dir=`cd "\`dirname "$0"\`/.." && pwd`
tmp=`mktemp -d`
trap 'rm -rf "$tmp"' EXIT
fail=0

(cd "$dir" && make -s qbe) || exit 1
objs=`cd "$dir" && ls *.o amd64/*.o arm64/*.o rv64/*.o i386/*.o | grep -v '^vec.o$'`
${CC:-cc} -std=c99 -DVEC_FAULT -c "$dir/vec.c" -I"$dir" -o "$tmp/vec.o" || exit 1
(cd "$dir" && ${CC:-cc} $objs "$tmp/vec.o" -o "$tmp/qbe-fault") || exit 1

# a[i+d] = a[i] + 1 and a[i] = a[i+d] + 1, at distances the vector loop gets wrong and at distances it gets right
for d in 1 2 3 -1 -3 4 0; do
	for f in fwd bwd; do
		if [ $f = fwd ]; then lo=0; so=$((4 * d)); else lo=$((4 * d)); so=0; fi
		cat > "$tmp/t.ssa" <<SSA
export function \$f(l %a, w %n) {
@start
@head
	%i =w phi @start 0, @latch %i2
	%c =w csltw %i, %n
	jnz %c, @body, @done
@body
	%t =l extsw %i
	%o =l mul %t, 4
	%ol =l add %o, $lo
	%pl =l add %a, %ol
	%x =w loadsw %pl
	%y =w add %x, 1
	%os =l add %o, $so
	%ps =l add %a, %os
	storew %y, %ps
	jmp @latch
@latch
	%i2 =w add %i, 1
	jmp @head
@done
	ret
}
SSA
		# a later iteration loads what an earlier one stored (a flow dependence within one vector of 4):
		# a[i+d] = a[i] with 1 <= d <= 3, or a[i] = a[i+d] with -3 <= d <= -1
		bad=0
		if [ $f = fwd ] && [ $d -ge 1 ] && [ $d -le 3 ]; then bad=1; fi
		if [ $f = bwd ] && [ $d -ge -3 ] && [ $d -le -1 ]; then bad=1; fi
		out=`"$tmp/qbe-fault" -V "$tmp/t.ssa" 2>&1 >/dev/null`
		if [ $bad = 1 ]; then
			case "$out" in
			*"breaks a dependence"*) ;;
			*) echo "vecchk: $f d=$d: the faulty vectorizer's loop was not stopped: $out"; fail=1 ;;
			esac
		elif [ -n "$out" ]; then
			echo "vecchk: $f d=$d: unexpected: $out"; fail=1
		fi
		if ! "$dir/qbe" -V "$tmp/t.ssa" >/dev/null 2>"$tmp/err"; then
			echo "vecchk: $f d=$d: the regular build fails:"; cat "$tmp/err"; fail=1
		fi
	done
done

# every loop the regular build vectorizes in the tests is checked
for m in -V -Y; do
	v=0; c=0
	for f in "$dir"/test/vec-*.ssa; do
		o=`"$dir/qbe" $m -R "$f" 2>&1 >/dev/null` || { echo "vecchk: $m $f: qbe failed: $o"; fail=1; }
		v=$((v + `echo "$o" | grep -c 'loop at .* vectorized'`))
		c=$((c + `echo "$o" | grep -c ' check: '`))
	done
	if [ $v != $c ]; then echo "vecchk: $m: $v loops vectorized, $c checked"; fail=1; fi
	echo "vecchk: $m: $v loops vectorized, `for f in "$dir"/test/vec-*.ssa; do "$dir/qbe" $m -R "$f" 2>&1 >/dev/null; done | grep -c ' verified:'` verified"
done
[ $fail = 0 ] && echo "vecchk: ok"
exit $fail
