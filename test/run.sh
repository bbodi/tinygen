#!/bin/sh
# Builds the test generators, emits the objects of every target, and runs the tests the
# host can run: the native target, and macos-x64 under Rosetta on arm64 macOS. It reports
# the targets it skips.
#
#   test/run.sh                  run the tests
#   test/run.sh --docker         also run the Linux targets in Docker (gcc image)
#   test/run.sh --save DIR       also copy every emitted object into DIR
#   test/run.sh --compare DIR    also check that every emitted object matches DIR
#
# The objects are deterministic, so --save before a change and --compare after it check
# that the change leaves the output byte-identical. Use two runs, never both flags in one:
# the save would write the reference the compare then reads. Run both with the same CC,
# flags, host and relative paths (CodeView embeds paths). A different compiler can order the
# arguments of nested builder calls differently, which changes the IR of the same code, so
# byte equality across compilers is not promised. Run it from the repository root.
set -eu
unset CDPATH

docker=0
save=""
compare=""
while [ $# -gt 0 ]; do
	case "$1" in
	--docker) docker=1 ;;
	--save) save="$2"; shift ;;
	--compare) compare="$2"; shift ;;
	*) echo "usage: test/run.sh [--docker] [--save DIR] [--compare DIR]" >&2; exit 2 ;;
	esac
	shift
done
# one run cannot do both: whatever directory names resolve to, the save could overwrite what
# the compare reads, and a run compared with itself always passes. Checked before any write.
if [ -n "$save" ] && [ -n "$compare" ]; then
	echo "--save and --compare cannot be used together: run --save on the old code, then --compare on the new" >&2
	exit 2
fi

out=${TG_TEST_OUT:-build/test}
mkdir -p "$out/obj"
# Saving into, or comparing with, the live object directory would compare the run with itself.
# Refuse before anything is generated. pwd -P resolves symlinks; a symlink to another directory is fine.
for dir in "$save" "$compare"; do
	[ -n "$dir" ] && [ -d "$dir" ] || continue
	if [ "$(cd -- "$dir" && pwd -P)" = "$(cd "$out/obj" && pwd -P)" ]; then
		echo "refusing $dir: it is the directory this run writes its objects to" >&2
		exit 2
	fi
done
# The objects this run emitted, one name per line. --save, --compare and the checks read this list,
# never a *.o glob: $out may hold objects of an older run, and they are not ours to read or delete.
manifest="$out/obj.manifest"
: > "$manifest"
# Git Bash or MSYS2 with MinGW-w64: there is no cc, and gcc's long double is the x87 type where
# tinygen's on Windows is MSVC's double, so the test mains are built with -mlong-double-64. They
# use Windows threads there, not pthreads.
case "$(uname -s)" in
MINGW*|MSYS*) cc=${CC:-gcc}; mainflags="-mlong-double-64"; libs="-lm" ;;
*) cc=${CC:-cc}; mainflags=""; libs="-lpthread -lm" ;;
esac
# smoke's object refers weakly to tg_weak_missing, which nothing defines: ld64 wants it allowed
case "$(uname -s)" in
Darwin) libs="$libs -Wl,-U,_tg_weak_missing" ;;
esac
failed=0
ran=""
skipped=""

fail() {
	echo "FAILED: $1"
	failed=1
}

os=$(uname -s)
arch=$(uname -m)
case "$os-$arch" in
Darwin-arm64) host=macos-arm64 ;;
Darwin-x86_64) host=macos-x64 ;;
Linux-x86_64) host=linux-x64 ;;
Linux-aarch64) host=linux-arm64 ;;
# MinGW-w64's gcc and GNU ld link the COFF objects (test/WINDOWS.md); test\run.bat covers MSVC
MINGW*-x86_64|MSYS*-x86_64) host=windows ;;
*) host="" ;;
esac

# TG_CHECK_IR checks the IR after each pass; it does not change the objects.
echo "building the generators"
$cc -std=c99 -Wall -DTG_CHECK_IR -Iinclude test/smoke.c src/tinygen.c -o "$out/smoke"
$cc -std=c99 -Wall -DTG_CHECK_IR -Iinclude test/abi.c src/tinygen.c -o "$out/abi"
$cc -std=c99 -O2 -Wall -DTG_CHECK_IR -Iinclude test/bench.c src/tinygen.c -o "$out/bench"
$cc -std=c99 -Wall -DTG_CHECK_IR -Iinclude test/cgen.c src/tinygen.c -o "$out/cgen"
$cc -std=c99 -Wall -DTG_CHECK_IR -Iinclude test/frame.c src/tinygen.c -o "$out/frame"
$cc -std=c99 -Wall -Wextra -DTG_CHECK_IR -Iinclude test/coverage.c src/tinygen.c -o "$out/coverage"
$cc -std=c99 -Wall -Wextra -DTG_CHECK_IR -Iinclude test/opt.c src/tinygen.c -o "$out/opt"

# Bad input must fail cleanly, not overflow or loop (the sanitizers catch those where the compiler has them).
echo "running the limits tests"
$cc -std=c99 -Wall -g -Iinclude test/limits.c src/tinygen.c -o "$out/limits"
# limits writes and removes these two generated files; it refuses to touch a file it did not make
limits_o="$out/limits-write-obj.tmp"
limits_c="$out/limits-write-c.tmp"
if rm -f "$limits_o" "$limits_c"; then
	"$out/limits" "$limits_o" "$limits_c" || failed=1
else
	fail "limits: cannot clear $limits_o and $limits_c"
fi
$cc -std=c99 -Wall -g -Iinclude test/unsupported.c src/tinygen.c -o "$out/unsupported"
"$out/unsupported" || failed=1
case "$(uname -s)" in
MINGW*|MSYS*) ;;
*)
	$cc -std=c99 -Wall -g -D_POSIX_C_SOURCE=200809L test/grow.c -o "$out/grow"
	"$out/grow" || failed=1
	;;
esac

# Every object, written to a fixed path, since an object records the path it was written to.
echo "emitting the objects"
emit_failed=0
emit() { # name, generator and its arguments; the generator's first argument is the output path
	name=$1
	shift
	# drop only this output's previous copy, so a failed run cannot leave a stale one to pass
	rm -f "$2"
	if ! "$@" > "$out/obj/$name.log" 2>&1; then
		cat "$out/obj/$name.log"
		fail "emit $name"
		emit_failed=1
		return 0
	fi
	if [ ! -s "$2" ]; then
		fail "emit $name: $2 is missing or empty"
		emit_failed=1
		return 0
	fi
	case "$2" in *.o) basename "$2" >> "$manifest" ;; esac
}
# obj_listed name: is the object in this run's manifest
obj_listed() {
	grep -Fxq -e "$1" "$manifest"
}
for t in linux-x64 linux-arm64 macos-arm64 macos-x64 windows windows-dwarf; do
	emit "smoke-$t" "$out/smoke" "$out/obj/smoke-$t.o" "$t"
done
for t in linux-x64 linux-arm64 macos-arm64 macos-x64 windows; do
	emit "abi-$t" "$out/abi" "$out/obj/abi-$t.o" "$t"
	emit "abi-$t-nopic" "$out/abi" "$out/obj/abi-$t-nopic.o" "$t" nopic
done
for t in linux-x64 linux-arm64 macos-arm64 macos-x64 windows; do
	emit "bench-$t" "$out/bench" "$out/obj/bench-$t.o" "$t" 2000 2000
done
for t in linux-x64 linux-arm64 macos-arm64 macos-x64 windows; do
	emit "coverage-$t" "$out/coverage" "$out/obj/coverage-$t.o" "$t"
done
for t in linux-x64 linux-arm64 macos-arm64 macos-x64 windows; do
	emit "opt-$t" "$out/opt" "$out/obj/opt-$t.o" "$t"
done
# the host's objects once more with TYG_OPT_FAST, for the same mains
if [ -n "$host" ]; then
	for g in smoke abi cgen coverage opt; do
		emit "$g-$host-fast" "$out/$g" "$out/obj/$g-$host-fast.o" "$host" fast
	done
	emit "bench-$host-fast" "$out/bench" "$out/obj/bench-$host-fast.o" "$host" 2000 2000 fast
fi
# every target at TYG_OPT_O2 and TYG_OPT_O3; abi without PIC too, where O3 inlines global procedures
for l in o2 o3; do
	for t in linux-x64 linux-arm64 macos-arm64 macos-x64 windows; do
		for g in smoke abi coverage opt; do
			emit "$g-$t-$l" "$out/$g" "$out/obj/$g-$t-$l.o" "$t" "$l"
		done
		emit "abi-$t-nopic-$l" "$out/abi" "$out/obj/abi-$t-nopic-$l.o" "$t" nopic "$l"
		emit "bench-$t-$l" "$out/bench" "$out/obj/bench-$t-$l.o" "$t" 2000 2000 "$l"
	done
	emit "smoke-windows-dwarf-$l" "$out/smoke" "$out/obj/smoke-windows-dwarf-$l.o" windows-dwarf "$l"
	if [ -n "$host" ]; then
		emit "cgen-$host-$l" "$out/cgen" "$out/obj/cgen-$host-$l.o" "$host" "$l"
		emit "frame-$host-$l" "$out/frame" "$out/obj/frame-$host-$l.o" "$host" "$l"
	fi
done
# frames: the refusals of every target run inside the generator, whose host object holds the large frames
for t in linux-x64 linux-arm64 macos-arm64 macos-x64 windows; do
	emit "frame-$t" "$out/frame" "$out/obj/frame-$t.o" "$t"
done
# an undefined symbol nothing refers to stays out of the object, like a C compiler's unused extern
while IFS= read -r b; do
	case "$b" in smoke-*.o) ! grep -a -q tg_unused_extern "$out/obj/$b" || fail "$b lists an unused extern" ;; esac
done < "$manifest"
# the C output is text, not an object: --save and --compare leave it out. A generator
# exits non-zero when C mode refuses a procedure. emit drops each output's old copy; the one
# only some hosts emit is dropped here.
rm -f "$out/obj/cgen-c-macos-x64.c"
emit cgen-c "$out/cgen" "$out/obj/cgen-c.c" c
[ -z "$host" ] || emit "cgen-$host" "$out/cgen" "$out/obj/cgen-$host.o" "$host"
emit smoke-c "$out/smoke" "$out/obj/smoke-c.c" c
emit abi-c "$out/abi" "$out/obj/abi-c.c" c
emit bench-c "$out/bench" "$out/obj/bench-c.c" c 2000 2000
emit coverage-c "$out/coverage" "$out/obj/coverage-c.c" c
# x86-64 C, for its x87 long double, when arm64 macOS can run it under Rosetta
if [ "$host" = macos-arm64 ] && arch -x86_64 /usr/bin/true 2> /dev/null; then
	emit cgen-c-macos-x64 "$out/cgen" "$out/obj/cgen-c-macos-x64.c" c-macos-x64
fi

if [ -n "$save" ] || [ -n "$compare" ]; then
	if [ ! -s "$manifest" ]; then
		fail "save/compare: this run emitted no objects"
	elif [ $emit_failed -ne 0 ]; then
		fail "save/compare skipped: an emit failed, the object set is incomplete"
	else
		if [ -n "$save" ]; then
			unsafe=0
			if { [ -e "$save" ] || [ -L "$save" ]; } && [ ! -d "$save" ]; then
				echo "not a directory: $save"
				unsafe=1
			fi
			# a reused directory with objects this run no longer emits would pass a later --compare
			for o in "$save"/*.o; do
				{ [ -e "$o" ] || [ -L "$o" ]; } || continue
				b=$(basename "$o")
				obj_listed "$b" || { echo "obsolete in $save: $b"; unsafe=1; }
			done
			# every destination is a plain file or absent, checked before the first copy: a symlink
			# (even a dangling one) or a directory would be written through or fail halfway
			while IFS= read -r b; do
				if [ -L "$save/$b" ] || { [ -e "$save/$b" ] && [ ! -f "$save/$b" ]; }; then
					echo "not a plain file in $save: $b"
					unsafe=1
				fi
				if [ -e "$save/$b.new.$$" ] || [ -L "$save/$b.new.$$" ]; then
					echo "temporary name taken in $save: $b.new.$$"
					unsafe=1
				fi
			done < "$manifest"
			if [ $unsafe -ne 0 ]; then
				fail "save into $save: use an empty directory, or one that holds only plain files of this run's objects"
			else
				mkdir -p "$save"
				saved=1
				# copy beside the target and rename over it: the rename replaces the entry, so a
				# hard link to the old file is not written through
				while IFS= read -r b; do
					if cp "$out/obj/$b" "$save/$b.new.$$" && mv -f "$save/$b.new.$$" "$save/$b"; then
						continue
					fi
					rm -f "$save/$b.new.$$"
					fail "save $b into $save"
					saved=0
					break
				done < "$manifest"
				[ $saved -eq 0 ] || echo "saved the objects in $save"
			fi
		fi
		if [ -n "$compare" ]; then
			differ=0
			[ -d "$compare" ] || { echo "not a directory: $compare"; differ=1; }
			# both directions: every emitted object is in $compare and equal, and $compare has no other
			while IFS= read -r b; do
				if [ ! -f "$compare/$b" ]; then
					echo "missing from $compare: $b"
					differ=1
				elif ! cmp -s "$out/obj/$b" "$compare/$b"; then
					echo "differs from $compare: $b"
					differ=1
				fi
			done < "$manifest"
			for o in "$compare"/*.o; do
				{ [ -e "$o" ] || [ -L "$o" ]; } || continue
				b=$(basename "$o")
				obj_listed "$b" || { echo "extra in $compare: $b"; differ=1; }
			done
			if [ $differ -eq 0 ]; then echo "every object matches $compare"; else fail "compare with $compare"; fi
		fi
	fi
fi

# run_native target arch_flags libs: links each test against its object, at -O0 and -O2
run_native() {
	t=$1
	flags=$2
	echo "linking and running smoke, abi, coverage and opt for $t at -O0 and -O2"
	for test in smoke abi coverage opt; do
		for o in -O0 -O2; do
			bin="$out/$test-$t$o"
			# shellcheck disable=SC2086
			if ! $cc $o $flags $mainflags "test/${test}_main.c" "$out/obj/$test-$t.o" -o "$bin" $libs > "$bin.log" 2>&1; then
				cat "$bin.log"
				fail "link $test $t $o"
				continue
			fi
			"$bin" > "$bin.log" 2>&1 || { cat "$bin.log"; fail "run $test $t $o"; }
		done
	done
	case "$t" in
	windows*) ;; # frame_main.c uses pthreads
	*-fast) ;;
	*)
		echo "linking and running frame for $t"
		for o in -O0 -O2; do
			bin="$out/frame-$t$o"
			# shellcheck disable=SC2086
			if ! $cc $o $flags test/frame_main.c "$out/obj/frame-$t.o" -o "$bin" $libs > "$bin.log" 2>&1; then
				cat "$bin.log"
				fail "link frame $t $o"
				continue
			fi
			"$bin" > "$bin.log" 2>&1 || { cat "$bin.log"; fail "run frame $t $o"; }
		done
		;;
	esac
	ran="$ran $t"
}

case "$os-$arch" in
Darwin-arm64)
	run_native macos-arm64 "-arch arm64"
	if arch -x86_64 /usr/bin/true 2> /dev/null; then
		run_native macos-x64 "-arch x86_64"
	else
		skipped="$skipped macos-x64(no Rosetta)"
	fi
	;;
Darwin-x86_64) run_native macos-x64 "" ;;
Linux-x86_64) run_native linux-x64 "" ;;
Linux-aarch64) run_native linux-arm64 "" ;;
MINGW*-x86_64|MSYS*-x86_64) run_native windows "" ;;
*) echo "no native target for $os-$arch" ;;
esac
case "$host" in
"") ;;
macos-arm64) for l in fast o2 o3; do run_native "$host-$l" "-arch arm64"; done ;;
*) for l in fast o2 o3; do run_native "$host-$l" ""; done ;;
esac

# run_cgen name flags input: compiles cgen_main.c with the C output or the host object and
# runs it. A warning about the C output fails it too.
run_cgen() {
	bin="$out/cgen-$1"
	# shellcheck disable=SC2086
	if ! $cc -std=c99 -Wall -Wextra $2 $cgen_san $mainflags "$3" test/cgen_main.c -o "$bin" -lm > "$bin.log" 2>&1 ||
		{ case "$3" in *.c) [ -s "$bin.log" ] ;; *) false ;; esac; }; then
		cat "$bin.log"
		fail "compile cgen $1"
		return 0
	fi
	if "$bin" > "$bin.log" 2>&1; then echo "cgen $1: $(tail -n 1 "$bin.log")"; else cat "$bin.log"; fail "run cgen $1"; fi
}
# c_show text: the generated lines behind a failed check, so the log shows what was there
c_show() {
	printf '%s\n' "$1" | head -n 8 | sed 's/^/    | /'
}
# c_func file name: the C text of one generated function
c_func() {
	sed -n "/^int64_t $2(int64_t p0) {\$/,/^}\$/p" "$1"
}
# c_lines file feature hint regex...: every regex (BRE) matches a line of file. A miss shows the
# lines that match hint (ERE), the nearest thing the C output has.
c_lines() {
	cfile=$1
	cfeat=$2
	chint=$3
	shift 3
	for cre in "$@"; do
		grep -q "$cre" "$cfile" && continue
		fail "cgen $cfeat: no line matches $cre"
		crel=$(grep -E -e "$chint" "$cfile" | head -n 8)
		c_show "${crel:-(no line matches the hint $chint)}"
	done
}
# c_has feature function body text...: the function body holds every fixed string
c_has() {
	cfeat=$1
	cfn=$2
	cbody=$3
	shift 3
	for ctext in "$@"; do
		printf '%s\n' "$cbody" | grep -qF "$ctext" && continue
		fail "cgen $cfeat: $cfn has no '$ctext'"
		c_show "$cbody"
	done
}
# c_lacks feature what body regex: no line of the function body matches the regex (ERE)
c_lacks() {
	if [ -z "$3" ]; then
		fail "cgen $1: $2 (the function is missing from the C output)"
	elif printf '%s\n' "$3" | grep -qE "$4"; then
		fail "cgen $1: $2"
		c_show "$(printf '%s\n' "$3" | grep -E "$4")"
	fi
}
# c_one_goto feature function body what: the function body has exactly one goto
c_one_goto() {
	if [ "$(printf '%s\n' "$3" | grep -c 'goto ')" != 1 ]; then
		fail "cgen $1: $2 has other gotos than $4"
		c_show "$(printf '%s\n' "$3" | grep 'goto ')"
	fi
}
# check_c_names file: the debug variables of cgen.c's build_debug are C variables of their
# debug types, the bitfield and packed records stay byte arrays, and the C compiles with -g.
# Each group below is one feature of the C output.
check_c_names() {
	# prototype and definition of the attribute-carrying functions
	[ "$(grep -c '^TYG_CONST .*tg_u64_not(' "$1")" = 2 ] || { fail "const prototype and definition"; c_show "$(grep 'tg_u64_not(' "$1")"; }
	[ "$(grep -c '^TYG_PURE TYG_READ_ONLY(1) .*tg_t_misfit(' "$1")" = 2 ] || { fail "pure reader prototype and definition"; c_show "$(grep 'tg_t_misfit(' "$1")"; }
	# debug variables: dbg_* declare C variables of their debug types
	c_lines "$1" "C names" 'dbg_|(total|int_1|v1_1|total_1|flag|small|a_1|node|next|color|count);$|arr\[3\]|Count' \
		'^	\(TYG_UNUSED \)\{0,1\}int64_t total;$' \
		'^	\(TYG_UNUSED \)\{0,1\}int32_t int_1;$' \
		'^	\(TYG_UNUSED \)\{0,1\}int64_t v1_1;$' \
		'^	\(TYG_UNUSED \)\{0,1\}int64_t total_1;$' \
		'^	\(TYG_UNUSED \)\{0,1\}_Bool flag;$' \
		'^	\(TYG_UNUSED \)\{0,1\}i16 small;$' \
		'^int64_t dbg_scalars(int64_t a, int32_t b) {$' \
		'^	\(TYG_UNUSED \)\{0,1\}int64_t a_1;$' \
		'^int64_t dbg_point(struct tyg_r[0-9]* pt) {$' \
		'^	\(TYG_UNUSED \)\{0,1\}struct Node node;$' \
		'^	\(TYG_UNUSED \)\{0,1\}struct Node \*next;$' \
		'^	\(TYG_UNUSED \)\{0,1\}enum Color color;$' \
		'^	\(TYG_UNUSED \)\{0,1\}int32_t arr\[3\];$' \
		'^	\(TYG_UNUSED \)\{0,1\}Count count;$' \
		'^typedef int64_t Count;$'
	# a pointer to struct Bits declares it, incomplete
	for decl in 'struct Bits {' 'struct Bits bits' 'struct Packed'; do
		if grep -q "$decl" "$1"; then
			fail "cgen C names: '$decl', yet it has no C form"
			c_show "$(grep "$decl" "$1")"
		fi
	done
	# typed memory: tagged accesses are typed lvalues, a tagged copy a struct assignment (operands
	# may be folded expressions, see tg_c_fold)
	c_lines "$1" "typed memory" 'struct tyg_r[0-9]* \*\)' \
		'= (float)((struct tyg_r[0-9]* \*)(.*))->f1;$' \
		'^	((struct tyg_r[0-9]* \*)(.*))->f3 = (int64_t)' \
		'^	(\*(struct tyg_r[0-9]* \*)(.*)) = (\*(struct tyg_r[0-9]* \*)(.*));$' \
		'^	((struct tyg_r[0-9]* \*)(.*))->u.l2.f2 = (int64_t)' \
		'^	((struct tyg_r[0-9]* \*)(.*&tg_t_glob.*))->f0.f0 = (int32_t)' \
		'^	((struct tyg_r[0-9]* \*)(.*))->f1.f3 = (int64_t)' \
		'^	((struct tyg_r[0-9]* \*)(.* - 32))->f2\[0\] = ((struct tyg_r[0-9]* \*)(.* - 8))->f1;$'
	# typed locals (tyg_local_typed): declared with their C types, read and written whole plainly
	c_lines "$1" "typed locals" 'TYG_ALIGNED\([0-9]+\) |^	l[0-9]+ = |\(uint64_t\)l[0-9]' \
		'^	TYG_UNUSED TYG_ALIGNED(8) int64_t l[0-9]*;$' \
		'^	TYG_UNUSED TYG_ALIGNED(8) void \*l[0-9]*;$' \
		'^	TYG_UNUSED TYG_ALIGNED(8) double l[0-9]*;$' \
		'^	TYG_UNUSED TYG_ALIGNED(4) int32_t l[0-9]*;$' \
		'^	l[0-9]* = (int64_t)v[0-9]*;$' \
		'(uint64_t)l[0-9]*' \
		'^	l[0-9]* = (void \*)'
	# expressions (tg_c_fold): tg_typed_locals returns one expression of its locals and constants
	c_lines "$1" "expressions: tg_typed_locals returns one expression" '^	return .*l[0-9]' \
		'^	return (int64_t).*l[0-9]*) \* UINT64_C(0x3e8).*(double)l[0-9]*.*(uint32_t)l[0-9]*'
	# structured control flow: tg_struct prints as for (;;), if/else, break and continue; the break
	# out of the outer loop is the one goto; its if (1) prints as the part that runs
	body=$(c_func "$1" tg_struct)
	c_lacks "structured" "tg_struct has an if on a known condition" "$body" '	if \((0|1)\) \{'
	c_has "structured" tg_struct "$body" '	for (;;) {' '	} else {' '	break;' '	continue;' '	if (!'
	c_one_goto "structured" tg_struct "$body" "the outer break"
	# a switch with its bodies (tyg_switch): cases inside, break and continue; the break out
	# of the loop from inside it is the one goto
	body=$(c_func "$1" tg_switch_body)
	c_has "switch body" tg_switch_body "$body" '	switch (' '	case 0ULL:' '	case 2ULL:' '	default:' '	break;' '	continue;'
	c_one_goto "switch body" tg_switch_body "$body" "the break out of the loop"
	# named records (tyg_type_name): their names, their fields', and a repeated name's suffix; a
	# field of a typed local of the record, named pz by its debug variable and aligned to 8, as pz.z
	c_lines "$1" "named records" 'struct (TYG_ALIGNED\([0-9]+\) )?Point|pz' \
		'^struct \(TYG_ALIGNED([0-9]*) \)\{0,1\}Point {$' \
		'^	int64_t x;$' \
		'^	int32_t y;$' \
		'^struct \(TYG_ALIGNED([0-9]*) \)\{0,1\}Point_2 {$' \
		'((struct Point \*)(.*))->y' \
		'^	pz\.z = ' \
		'^	TYG_UNUSED TYG_ALIGNED(8) struct Point_2 pz;$'
	# block layout: an entry block filled last prints first (tg_c_entry_first)
	body=$(c_func "$1" tg_entry_last)
	c_lacks "entry" "tg_entry_last still jumps to its entry block" "$body" 'goto '
	# a variable's value read as the variable (tg_c_forward_vars): acc = acc ^ (acc << 13)
	body=$(c_func "$1" tg_forward)
	printf '%s\n' "$body" | grep -q 'acc = .*acc) ^ .*acc) << ' || {
		fail "cgen forward: tg_forward does not read acc as acc"
		c_show "$body"
	}
	# a local assigned and read once folds into its read (tg_c_fold_locals): no local left
	body=$(c_func "$1" tg_chain)
	c_lacks "chain" "tg_chain keeps a local" "$body" 'l[0-9]'
	# no goto to the label right after it
	if adjacent=$(awk '/^\t*goto B[0-9]+;$/ { g = $1 " " $2; sub(/^.*goto /, "", g); sub(/;$/, "", g); next_is = g ":;"; next }
		next_is != "" && $0 == next_is { found = 1; print "goto to " next_is } { next_is = "" } END { exit !found }' "$1"); then
		fail "cgen labels: a goto to the label right after it"
		c_show "$adjacent"
	fi
	# tyg_branch_table: one C switch, its cases and default
	c_lines "$1" "switch: one C switch for tg_switch" '^	switch \(.*case [0-9]+ULL' \
		'^	switch (.*) { case 0ULL: goto B[0-9]*; case 5ULL: goto B[0-9]*; case 18446744073709551613ULL: goto B[0-9]*; case 9223372036854775808ULL: goto B[0-9]*; default: goto B[0-9]*; }$'
	# the C compiles
	if $cc -std=c99 -Wall -Wextra -g -O2 -c "$1" -o "$out/cgen-c-g.o" > "$out/cgen-c-g.log" 2>&1 && [ ! -s "$out/cgen-c-g.log" ]; then
		echo "cgen C names: checked, compiles with -g -O2"
	else
		cat "$out/cgen-c-g.log"
		fail "compile cgen C with -g -O2"
	fi
	# C23 is the default of newer compilers, and has no tentative thread locals
	if echo 'int x;' | $cc -std=c23 -x c -c - -o "$out/c23-probe.o" 2> /dev/null; then
		if $cc -std=c23 -c "$1" -o "$out/cgen-c23.o" > "$out/cgen-c23.log" 2>&1; then
			echo "cgen C23: compiles"
		else
			cat "$out/cgen-c23.log"
			fail "compile cgen C as C23"
		fi
	fi
}
c_start=$(date +%s)
# a sanitizing $cc checks function types: cc_two_sigs, abi_main and coverage_main call a symbol as another signature on purpose
cgen_san=
case "$cc" in *-fsanitize=*)
	echo "int main(void) { return 0; }" > "$out/san-fn-probe.c"
	# shellcheck disable=SC2086
	if $cc -fno-sanitize=function "$out/san-fn-probe.c" -o "$out/san-fn-probe" > "$out/san-fn-probe.log" 2>&1 && [ ! -s "$out/san-fn-probe.log" ]; then
		cgen_san=-fno-sanitize=function
	fi ;;
esac
if [ -f "$out/obj/cgen-c.c" ]; then
	echo "checking the C output"
	run_cgen c-O0 -O0 "$out/obj/cgen-c.c"
	run_cgen c-O2 -O2 "$out/obj/cgen-c.c"
	ubsan="-O1 -fsanitize=undefined -fno-sanitize-recover=undefined"
	echo "int main(void) { return 0; }" > "$out/ubsan-probe.c"
	# cc_two_sigs calls one symbol as two signatures on purpose; clang 21's function check refuses that
	echo "int main(void) { return 0; }" > "$out/ubsan-fn-probe.c"
	# shellcheck disable=SC2086
	if $cc $ubsan -fno-sanitize=function "$out/ubsan-fn-probe.c" -o "$out/ubsan-fn-probe" > /dev/null 2>&1; then
		ubsan="$ubsan -fno-sanitize=function"
	fi
	# shellcheck disable=SC2086
	if $cc $ubsan "$out/ubsan-probe.c" -o "$out/ubsan-probe" > /dev/null 2>&1; then
		run_cgen c-ubsan "$ubsan" "$out/obj/cgen-c.c"
	else
		echo "cgen c-ubsan: skipped, $cc does not accept $ubsan"
		skipped="$skipped cgen-ubsan"
	fi
	[ ! -f "$out/obj/cgen-$host.o" ] || run_cgen "$host-O0" -O0 "$out/obj/cgen-$host.o"
	for l in fast o2 o3; do
		[ ! -f "$out/obj/cgen-$host-$l.o" ] || run_cgen "$host-$l-O0" -O0 "$out/obj/cgen-$host-$l.o"
	done
	# cd_ptrs is read-only data that holds addresses: a text relocation in the image fails the link
	case "$host" in linux-*)
		[ ! -f "$out/obj/cgen-$host.o" ] || run_cgen "$host-pie" "-O0 -pie -Wl,-z,text" "$out/obj/cgen-$host.o" ;;
	esac
	check_c_names "$out/obj/cgen-c.c"
	if [ -f "$out/obj/cgen-c-macos-x64.c" ]; then
		run_cgen c-macos-x64-O0 "-arch x86_64 -O0" "$out/obj/cgen-c-macos-x64.c"
		run_cgen c-macos-x64-O2 "-arch x86_64 -O2" "$out/obj/cgen-c-macos-x64.c"
	fi
fi

# run_c_suite name main extra_flags: compiles the generator's C output, where a warning fails
# it, at -O0 and -O2, links it with its main like run_native does, and runs it. bench has no
# main: its C is compiled only. $4 is for the compile alone.
run_c_suite() {
	src="$out/obj/$1-c.c"
	[ -f "$src" ] || return 0
	for o in -O0 -O2; do
		bin="$out/$1-c$o"
		# shellcheck disable=SC2086
		if ! $cc -std=c99 -Wall -Wextra $o ${4:-} -c "$src" -o "$bin.o" > "$bin.log" 2>&1 || [ -s "$bin.log" ]; then
			cat "$bin.log"
			fail "compile $1 c$o"
			continue
		fi
		if [ -z "$2" ]; then echo "$1 c$o: compiled"; continue; fi
		# shellcheck disable=SC2086
		if ! $cc $o $3 $cgen_san $mainflags "$2" "$bin.o" -o "$bin" $libs > "$bin.log" 2>&1; then
			cat "$bin.log"
			fail "link $1 c$o"
			continue
		fi
		if "$bin" > "$bin.log" 2>&1; then echo "$1 c$o: $(tail -n 1 "$bin.log")"; else cat "$bin.log"; fail "run $1 c$o"; fi
	done
}
if [ -f "$out/obj/smoke-c.c" ]; then
	echo "compiling and running smoke, abi and bench from their C output at -O0 and -O2"
	# smoke names a data symbol .Lmsg, an assembler local: clang's AddressSanitizer renames a global it
	# instruments to .Lmsg.<hash> and the assembler then reports an undefined temporary symbol
	run_c_suite smoke test/smoke_main.c "" -fno-sanitize=address
	run_c_suite abi test/abi_main.c -DTG_FAR_COUNT=2500 # see build_far in abi.c
	run_c_suite coverage test/coverage_main.c ""
	# bench's 2000 procedures call each other in cycles: clang's inliner needs minutes and gigabytes
	# for them at -O2 (gcc takes seconds), and a compile that only checks for warnings needs no inlining
	run_c_suite bench "" "" -fno-inline
fi
echo "the C checks took $(($(date +%s) - c_start)) s"

# llvm_tool name: the path of llvm-<name>, from PATH or an LLVM install directory
llvm_tool() {
	command -v "llvm-$1" 2> /dev/null && return 0
	found=""
	best=-1
	# the glob sorts as text, where llvm-9 follows llvm-21: compare the version numbers
	for d in /usr/lib/llvm-*/bin; do
		[ -x "$d/llvm-$1" ] || continue
		n=${d#/usr/lib/llvm-}
		n=${n%%/*}
		n=${n%%.*}
		case "$n" in "" | *[!0-9]*) n=0 ;; esac
		if [ "$n" -gt "$best" ]; then best=$n; found="$d/llvm-$1"; fi
	done
	if [ -z "$found" ]; then
		for d in /opt/homebrew/opt/llvm/bin /usr/local/opt/llvm/bin; do
			[ -x "$d/llvm-$1" ] && { found="$d/llvm-$1"; break; }
		done
	fi
	[ -n "$found" ] && echo "$found"
}

# Every object of every target, read back by LLVM's tools: the object parses with no error, has its
# symbols and relocations, its DWARF verifies and its CodeView reads, and the visibilities and section
# flags are the ones coverage.c asked for. A missing tool skips its checks with a message, or fails
# the run when TG_REQUIRE_LLVM=1.
readobj=$(llvm_tool readobj) || readobj=""
objdump=$(llvm_tool objdump) || objdump=""
dwarfdump=$(llvm_tool dwarfdump) || dwarfdump=""
pdbutil=$(llvm_tool pdbutil) || pdbutil=""
objcopy=$(llvm_tool objcopy) || objcopy=""
# TG_REQUIRE_LLVM=1 (CI) turns a missing tool into a failure; by default its checks are skipped
require_llvm() {
	[ "${TG_REQUIRE_LLVM:-0}" != 1 ] || [ -n "$2" ] || fail "llvm-$1 not found and TG_REQUIRE_LLVM=1"
}
require_llvm readobj "$readobj"
require_llvm objdump "$objdump"
require_llvm dwarfdump "$dwarfdump"
require_llvm pdbutil "$pdbutil"
v="$out/validate"
mkdir -p "$v"

# expect label actual expected
expect() {
	[ "$2" = "$3" ] || fail "$1: got '$2', want '$3'"
}

# check_object file prefix symbols...: readobj and objdump accept it, and each symbol is in it
check_object() {
	obj=$1
	prefix=$2
	shift 2
	b=$(basename "$obj")
	if ! "$readobj" --file-headers --sections --symbols --relocations "$obj" > "$v/$b.readobj" 2>&1 ||
		grep -qiE 'error|warning' "$v/$b.readobj"; then
		fail "llvm-readobj on $b"
		grep -iE 'error|warning' "$v/$b.readobj" | head -n 3
		return 0
	fi
	if ! "$objdump" -d -r "$obj" > "$v/$b.objdump" 2>&1 || grep -qiE 'error|warning' "$v/$b.objdump" || [ ! -s "$v/$b.objdump" ]; then
		fail "llvm-objdump on $b"
		grep -iE 'error|warning' "$v/$b.objdump" | head -n 3
		return 0
	fi
	for sym in "$@"; do
		grep -qE "^ +Name: $prefix$sym( |\$)" "$v/$b.readobj" || fail "$b: no symbol $sym"
	done
	relocs=$(grep -cE 'R_X86_64_|R_AARCH64_|IMAGE_REL_|ARM64_RELOC_|X86_64_RELOC_' "$v/$b.readobj" || true)
	[ "$relocs" -gt 0 ] || fail "$b: no relocations"
}

# check_switch_lines object: each compare of opt.c's tg_opt_switch is on the switch's line 10, not on
# a case's (20 to 27). At least one per case, and the cases have lines of their own.
check_switch_lines() {
	b=$(basename "$1")
	"$dwarfdump" --debug-line "$1" > "$v/$b.lines" 2>&1 || { fail "llvm-dwarfdump --debug-line $b"; return 0; }
	"$objdump" -d --no-show-raw-insn "$1" > "$v/$b.code" 2>&1 || { fail "llvm-objdump $b"; return 0; }
	# an address is compared as text, with its zeros in front
	bad=$(awk '
		function hex(s) { while (length(s) < 16) s = "0" s; return s }
		FNR == 1 { nfile++ }
		nfile == 1 && /^0x/ { at[n] = hex(substr($1, 3)); line[n++] = $2; if ($2 >= 20 && $2 <= 27 && !($2 in seen)) { seen[$2] = 1; cases++ } next }
		nfile == 2 && /^[0-9a-f]+ <.*>:$/ { inside = $2 ~ /^<_?tg_opt_switch>:$/; next }
		nfile == 2 && inside && $2 ~ /^(cmp|test|ccmp|cbn?z|tbn?z)/ {
			pc = $1
			sub(/:$/, "", pc)
			pc = hex(pc)
			for (i = 0; i < n && at[i] <= pc; i++) l = line[i]
			compares++
			if (l != 10) print $1 " " $2 " is on line " l
		}
		END { if (compares < 8 || cases != 8) print compares + 0 " compares, " cases + 0 " cases with a line" }
	' "$v/$b.lines" "$v/$b.code")
	[ -z "$bad" ] || { printf '%s\n' "$bad"; fail "$b: tg_opt_switch has a compare off line 10"; }
}

# elf_sections file: "name type flags" of the tg_ sections, from readelf
elf_sections() {
	readelf -SW "$1" | sed 's/^ *\[ *[0-9]*\] *//' | awk '$1 ~ /^\.tg_/ { print $1, $2, $7 }'
}
# elf_symbols file: "name bind visibility" of the tg_vis symbols
elf_symbols() {
	readelf -sW "$1" | awk '$8 ~ /^tg_vis_/ { print $8, $5, $6 }'
}
# macho_symbols file: "name private-extern" of the tg_vis symbols
macho_symbols() {
	"$readobj" --symbols "$1" | awk '/^  Symbol \{/ { name = ""; priv = "no" } $1 == "Name:" { name = $2 } /PrivateExtern/ { priv = "yes" }
		/^  \}/ { if (name ~ /^_tg_vis_/) print name, priv }'
}
# macho_sections file: "name segment type attributes" of the tg_ sections
macho_sections() {
	"$readobj" --sections "$1" | awk '/^  Section \{/ { n = ""; seg = ""; t = ""; a = "" } $1 == "Name:" { n = $2 } $1 == "Segment:" { seg = $2 }
		$1 == "Type:" { t = $2 } $1 == "Attributes" { a = $3 } /^  \}/ { if (n ~ /^tg_/) print n, seg, t, a }'
}
# coff_sections file: "name characteristics" of the tg_ sections
coff_sections() {
	"$readobj" --sections "$1" | awk '$1 == "Name:" { n = $2 } $1 == "Characteristics" { print n, $3 }' | grep '^tg_'
}

check_flags() {
	c="$out/obj/coverage-$1.o"
	case "$1" in
	linux-*)
		if command -v readelf > /dev/null 2>&1; then
			expect "$1 section flags" "$(elf_sections "$c" | LC_ALL=C sort | tr '\n' ';')" \
				".tg_ro PROGBITS A;.tg_rw PROGBITS WA;.tg_rwtls PROGBITS WAT;.tg_rwzero NOBITS WA;.tg_tls PROGBITS AT;.tg_tlszero NOBITS WAT;.tg_x PROGBITS AX;.tg_zero NOBITS A;"
			expect "$1 symbol visibility" "$(elf_symbols "$c" | LC_ALL=C sort | tr '\n' ';')" \
				"tg_vis_data_default GLOBAL DEFAULT;tg_vis_data_hidden GLOBAL HIDDEN;tg_vis_default GLOBAL DEFAULT;tg_vis_hidden GLOBAL HIDDEN;tg_vis_hidden_protected GLOBAL HIDDEN;tg_vis_local LOCAL DEFAULT;tg_vis_protected GLOBAL PROTECTED;tg_vis_read GLOBAL DEFAULT;"
		else
			echo "flags $1: skipped, no readelf"
			skipped="$skipped flags-$1"
		fi
		;;
	macos-*)
		# Mach-O has no thread local named sections here, no protected visibility, and no read-only zero fill
		expect "$1 section flags" "$(macho_sections "$c" | awk '{ $4 = ($1 == "tg_x" && $4 != "(0x0)") ? "code" : $4; print }' | LC_ALL=C sort | tr '\n' ';')" \
			"tg_ro __TEXT Regular (0x0);tg_rw __DATA Regular (0x0);tg_rwzero __DATA ZeroFill (0x0);tg_x __TEXT Regular code;tg_zero __DATA ZeroFill (0x0);"
		expect "$1 symbol visibility" "$(macho_symbols "$c" | LC_ALL=C sort | tr '\n' ';')" \
			"_tg_vis_data_default no;_tg_vis_data_hidden yes;_tg_vis_default no;_tg_vis_hidden yes;_tg_vis_hidden_protected yes;_tg_vis_local no;_tg_vis_protected no;_tg_vis_read no;"
		;;
	windows)
		# COFF has no visibilities: every global is External
		expect "$1 section flags" "$(coff_sections "$c" | LC_ALL=C sort | tr '\n' ';')" \
			"tg_ro (0x40300040);tg_rw (0xC0300040);tg_rwzero (0xC0300080);tg_x (0x60500020);tg_zero (0x40300080);"
		for sym in tg_vis_default tg_vis_hidden tg_vis_protected tg_vis_data_hidden; do
			expect "$1 $sym class" "$("$readobj" --symbols "$c" | grep -A7 "Name: $sym\$" | grep -m1 StorageClass | awk '{ print $2 }')" External
		done
		;;
	esac
}

if [ -z "$readobj" ] || [ -z "$objdump" ]; then
	echo "object checks: skipped, no llvm-readobj or llvm-objdump"
	skipped="$skipped object-checks"
else
	echo "checking the objects with $readobj"
	for t in linux-x64 linux-arm64 macos-arm64 macos-x64 windows; do
		p=""
		case "$t" in macos-*) p="_" ;; esac
		for l in "" -o2 -o3; do
			check_object "$out/obj/smoke-$t$l.o" "$p" tg_add tg_fib tg_sum tg_call_cb
			check_object "$out/obj/abi-$t$l.o" "$p" tg_a16_sum tg_call_c tg_call_vread
			check_object "$out/obj/coverage-$t$l.o" "$p" tg_move_dyn tg_noalias_add tg_proto_callee tg_proto_addr tg_blocks tg_volatile tg_vis_hidden tg_vis_read tg_in_x
			check_object "$out/obj/opt-$t$l.o" "$p" tg_opt_ovf tg_opt_irr tg_opt_immutable_32 tg_opt_as_variadic tg_opt_switch tg_opt_weak opt_weak
		done
		check_flags "$t"
	done
	for l in "" -o2 -o3; do check_object "$out/obj/smoke-windows-dwarf$l.o" "" tg_add tg_fib; done
	echo "object checks done"
fi

if [ -z "$dwarfdump" ]; then
	echo "DWARF checks: skipped, no llvm-dwarfdump"
	skipped="$skipped dwarf"
else
	for l in "" -o2 -o3; do
		for t in linux-x64 linux-arm64 macos-arm64 macos-x64 windows-dwarf; do
			for g in smoke abi coverage opt; do
				[ "$t" != windows-dwarf ] || [ $g = smoke ] || continue
				o=$g-$t$l
				"$dwarfdump" --verify "$out/obj/$o.o" > "$v/$o.dwarf" 2>&1 && grep -q '^No errors' "$v/$o.dwarf" || { tail -n 5 "$v/$o.dwarf"; fail "llvm-dwarfdump --verify $o"; }
			done
			[ "$t" != windows-dwarf ] || continue
			# coverage.c declares a variable of tyg_type_volatile's type
			"$dwarfdump" "$out/obj/coverage-$t$l.o" 2> /dev/null | grep -q DW_TAG_volatile_type || fail "coverage-$t$l: no DW_TAG_volatile_type"
			[ -z "$objdump" ] || check_switch_lines "$out/obj/opt-$t$l.o"
		done
	done
	echo "DWARF verified"
fi

if [ -z "$readobj" ]; then
	skipped="$skipped codeview"
else
	for g in smoke coverage abi opt; do for l in "" -o2 -o3; do
		o=$g-windows$l
		if ! "$readobj" --codeview "$out/obj/$o.o" > "$v/$o.codeview" 2>&1 || ! grep -q CodeViewTypes "$v/$o.codeview" || grep -qiE 'error|warning' "$v/$o.codeview"; then
			fail "llvm-readobj --codeview $o"
		fi
	done; done
	if [ -n "$pdbutil" ]; then
		for l in "" -o2 -o3; do
			for sym in smoke:tg_add coverage:tg_move_dyn abi:tg_a16_sum opt:tg_opt_switch; do
				o=${sym%:*}-windows$l
				"$pdbutil" dump --symbols --types "$out/obj/$o.o" > "$v/$o.pdbutil" 2>&1 || fail "llvm-pdbutil dump $o"
				grep -q "S_GPROC32.*${sym#*:}" "$v/$o.pdbutil" || fail "llvm-pdbutil: no S_GPROC32 for ${sym#*:} in $o"
			done
		done
	else
		echo "llvm-pdbutil: skipped, not found"
		skipped="$skipped pdbutil"
	fi
	echo "CodeView read"
fi

# arm64 Linux, run under qemu-aarch64. A host with no arm64 libc cannot link smoke_main.c, so
# coverage_main.c runs free standing: it has no libc and its own _start. The read-only zero section
# stays out: lld puts it in a read-only segment with a bss, which qemu refuses to load.
if [ "$host" = linux-arm64 ]; then
	: # run_native has run it
elif command -v qemu-aarch64 > /dev/null 2>&1 && command -v clang > /dev/null 2>&1 && command -v ld.lld > /dev/null 2>&1 && [ -n "$objcopy" ]; then
	a="$out/arm64"
	mkdir -p "$a"
	if clang --target=aarch64-linux-gnu -ffreestanding -fno-builtin -fno-stack-protector -O1 -DCOV_FREESTANDING -c test/coverage_main.c -o "$a/main.o" > "$a/log" 2>&1 &&
		"$objcopy" --remove-section .tg_zero "$out/obj/coverage-linux-arm64.o" "$a/cov.o" >> "$a/log" 2>&1 &&
		ld.lld -static -nostdlib -e _start "$a/main.o" "$a/cov.o" -o "$a/cov" >> "$a/log" 2>&1; then
		if qemu-aarch64 "$a/cov" > "$a/run.log" 2>&1; then
			echo "arm64 coverage under qemu: $(tail -n 1 "$a/run.log")"
			ran="$ran arm64-coverage(qemu)"
		else
			cat "$a/run.log"
			fail "run arm64 coverage under qemu"
		fi
	else
		cat "$a/log"
		fail "build arm64 coverage"
	fi
else
	echo "arm64 under qemu: skipped, needs qemu-aarch64, clang, ld.lld and llvm-objcopy"
	skipped="$skipped linux-arm64(qemu)"
fi

if [ $docker -eq 1 ]; then
	for t in linux-arm64 linux-x64; do
		case "$t" in linux-arm64) plat=linux/arm64 ;; *) plat=linux/amd64 ;; esac
		case "$ran" in *" $t"*) continue ;; esac
		echo "running $t in Docker"
		if docker run --rm --platform "$plat" -v "$PWD:/src" -w /src -e CC=gcc -e "TG_TEST_OUT=$out/docker-$t" \
			gcc:14 sh test/run.sh > "$out/docker-$t.log" 2>&1; then
			ran="$ran $t(docker)"
		else
			cat "$out/docker-$t.log"
			fail "docker $t"
		fi
	done
fi
for t in linux-x64 linux-arm64; do
	case "$ran" in *" $t"*) ;; *) skipped="$skipped $t" ;; esac
done
case "$ran" in *" windows"*) ;; *) skipped="$skipped windows(see test/WINDOWS.md)" ;; esac

echo "ran:    $ran"
echo "skipped:$skipped"
if [ $failed -ne 0 ]; then
	echo "some tests FAILED"
	exit 1
fi
echo "all passed"
