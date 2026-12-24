#!/bin/sh
# Compares tinygen's opt levels with C compilers on the C output of the same module: the time to
# compile and the time the code takes. Every kernel's checksum must match gcc -O2's, else it fails.
#
#   test/bench_opt_run.sh        about a minute; run it from the repository root, on an idle machine
#
# GCC and CLANG name the compilers (default gcc and clang; clang is optional), ROUNDS the runs of
# each backend (default 2). The tables show the best time. Compiles and runs that are timed never
# overlap, only the untimed builds do.
set -eu
unset CDPATH

gcc=${GCC:-gcc}
clang=${CLANG:-clang}
rounds=${ROUNDS:-2}
out=${BENCH_OPT_OUT:-build/bench_opt}
# no contraction: a fused multiply-add rounds differently, and the checksums compare exactly
cflags="-std=c99 -Wall -Wextra -ffp-contract=off"
levels="fast o1 o2 o3"
mkdir -p "$out"

die() {
	echo "FAILED: $1" >&2
	exit 1
}
command -v "$gcc" > /dev/null 2>&1 || die "$gcc not found"

now_ms() {
	t=$(date +%s%N)
	case "$t" in
	*[!0-9]*) perl -MTime::HiRes=time -e 'printf "%.3f\n", time*1e3' ;; # no %N in this date
	*) echo "$t" | awk '{ printf "%.3f\n", $1/1e6 }' ;;
	esac
}
# best n cmd...: the least of the numbers that n runs of cmd print
best() {
	n=$1
	shift
	: > "$out/best"
	while [ "$n" -gt 0 ]; do
		"$@" >> "$out/best" || return 1
		n=$((n - 1))
	done
	sort -n "$out/best" | head -n 1
}
# cc_ms cc flags in.c out.o: the wall time of one compile, which must print no warning
cc_ms() {
	t0=$(now_ms)
	# shellcheck disable=SC2086
	"$1" $cflags $2 -c "$3" -o "$4" > "$4.log" 2>&1 || { cat "$4.log" >&2; return 1; }
	t1=$(now_ms)
	[ ! -s "$4.log" ] || { cat "$4.log" >&2; return 1; }
	echo "$t0 $t1" | awk '{ printf "%.3f\n", $2 - $1 }'
}
# the generators print their own time, which leaves the process start out
gen_ms() { # out target level
	"$out/gen" "$1" "$2" "$3" > "$out/gen.log" || return 1
	awk '{ print $NF }' "$out/gen.log"
}
bench_ms() { # out target [level]
	"$out/bench" "$1" "$2" 2000 2000 ${3:+"$3"} > "$out/bench.log" || return 1
	awk '{ print $(NF - 1) }' "$out/bench.log"
}

echo "building"
pids=""
"$gcc" $cflags -O2 -Iinclude test/bench_opt.c src/tinygen.c -o "$out/gen" & pids="$pids $!"
"$gcc" -std=c99 -O2 -Wall -Iinclude test/bench.c src/tinygen.c -o "$out/bench" & pids="$pids $!"
"$gcc" $cflags -O2 -c test/bench_opt_main.c -o "$out/main.o" & pids="$pids $!"
for pid in $pids; do wait "$pid" || die "build"; done

case "$(uname -s)-$(uname -m)" in
Darwin-arm64) host=macos-arm64 ;;
Darwin-x86_64) host=macos-x64 ;;
Linux-x86_64) host=linux-x64 ;;
Linux-aarch64) host=linux-arm64 ;;
MINGW*-x86_64|MSYS*-x86_64) host=windows ;;
*) die "no native target for this host" ;;
esac

# compile times: "<backend> <ms>" for the kernels, then for test/bench.c
echo "timing the compiles"
: > "$out/kernels.ms"
: > "$out/procs.ms"
backends=""
for l in $levels; do
	ms=$(best 10 gen_ms "$out/$l.o" host "$l") || die "bench_opt $l"
	echo "$l $ms" >> "$out/kernels.ms"
	ms=$(best 3 bench_ms "$out/procs-$l.o" "$host" "$l") || die "bench $l"
	echo "$l $ms" >> "$out/procs.ms"
	backends="$backends $l"
done
emit=$(best 10 gen_ms "$out/kernels.c" c o1) || die "bench_opt c"
c_backend() { # name cc flags
	ms=$(best 3 cc_ms "$2" "$3" "$out/kernels.c" "$out/$1.o") || die "$1"
	echo "$1 $emit $ms" | awk '{ print $1, $2 + $3 }' >> "$out/kernels.ms"
	backends="$backends $1"
}
for o in O0 O1 O2 O3; do c_backend "gcc-$o" "$gcc" "-$o"; done
if command -v "$clang" > /dev/null 2>&1; then c_backend clang-O2 "$clang" -O2; else echo "no $clang: skipped"; fi
emit=$(best 3 bench_ms "$out/procs.c" c) || die "bench c"
ms=$(cc_ms "$gcc" -O2 "$out/procs.c" "$out/procs-c.o") || die "bench c with gcc -O2"
echo "gcc-O2 $emit $ms" | awk '{ print $1, $2 + $3 }' >> "$out/procs.ms"

echo "running the kernels"
for b in $backends; do
	"$gcc" "$out/main.o" "$out/$b.o" -o "$out/run-$b" || die "link $b"
done
: > "$out/runs"
r=0
while [ "$r" -lt "$rounds" ]; do # a slow moment of the machine hits one round of a backend, not all
	for b in $backends; do
		"$out/run-$b" > "$out/run.log" || die "run $b"
		sed "s/^/$b /" "$out/run.log" >> "$out/runs"
	done
	r=$((r + 1))
done

compile_table() { # file title
	awk -v title="$2" '
	{ name[NR] = $1; ms[$1] = $2 }
	END {
		printf "\n%s\n%-10s %10s %18s\n", title, "backend", "ms", "speedup vs gcc-O2"
		for (i = 1; i <= NR; i++) printf "%-10s %10.2f %17.1fx\n", name[i], ms[name[i]], ms["gcc-O2"]/ms[name[i]]
	}' "$1"
}
compile_table "$out/kernels.ms" "Compile time, the 10 kernels (C: tinygen's C output plus the C compiler)"
compile_table "$out/procs.ms" "Compile time, test/bench.c, 2000 procedures and 2000 data symbols (native: with debug info, gcc: without)"

awk -v rounds="$rounds" -v list="$backends" '
$2 == "kernel" {
	if (!($3 in seen)) { seen[$3] = 1; kernel[++nk] = $3 }
	key = $1 SUBSEP $3
	count[key]++
	if ((key in sum) && sum[key] != $4) { print "MISMATCH " $3 ": " $1 " differs between rounds"; bad = 1 }
	sum[key] = $4
	if (!(key in ms) || $5 < ms[key]) ms[key] = $5
}
$2 == "total" { if ($3 > total[$1]) total[$1] = $3 }
END {
	nb = split(list, b, " ")
	if (nk != 10) { print "MISMATCH: " nk " kernels, not 10"; bad = 1 }
	for (i = 1; i <= nk; i++) for (j = 1; j <= nb; j++) {
		key = b[j] SUBSEP kernel[i]
		if (count[key] != rounds) { print "MISMATCH " kernel[i] ": " b[j] " ran it " count[key] + 0 " times"; bad = 1 }
		else if (sum[key] != sum["gcc-O2" SUBSEP kernel[i]]) {
			print "MISMATCH " kernel[i] ": " b[j] " " sum[key] ", gcc-O2 " sum["gcc-O2" SUBSEP kernel[i]]
			bad = 1
		}
	}
	if (bad) exit 1
	head = sprintf("%-13s", "")
	for (j = 1; j <= nb; j++) head = head sprintf(" %8s", b[j])
	print "\nRun time, ms\n" head
	for (i = 1; i <= nk; i++) {
		printf "%-13s", kernel[i]
		for (j = 1; j <= nb; j++) printf " %8.1f", ms[b[j], kernel[i]]
		print ""
	}
	printf "%-13s", "whole run"
	for (j = 1; j <= nb; j++) printf " %8.0f", total[b[j]]
	print "\n\nRun time against gcc -O2 (2.00x: half as fast)\n" head
	for (i = 1; i <= nk; i++) {
		printf "%-13s", kernel[i]
		for (j = 1; j <= nb; j++) {
			x = ms[b[j], kernel[i]] / ms["gcc-O2", kernel[i]]
			logs[j] += log(x)
			printf " %7.2fx", x
		}
		print ""
	}
	printf "%-13s", "geomean"
	for (j = 1; j <= nb; j++) printf " %7.2fx", exp(logs[j]/nk)
	print "\n\nall " nk " checksums match gcc -O2 on " nb " backends"
}' "$out/runs" || die "checksums"
