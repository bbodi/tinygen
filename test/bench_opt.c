// Ten benchmark kernels in one module, built through the public API: the same builder calls give
// a native object at any opt level, or C for a C compiler. test/bench_opt_main.c runs them and
// test/bench_opt_run.sh compares the levels with gcc and clang.
//
//     cc -std=c99 -O2 -Iinclude test/bench_opt.c src/tinygen.c -o build/bench_opt
//     build/bench_opt out.o host o2
//
// It prints the time to build and write the module. A front end's habits are kept on purpose:
// variables live in locals, and repeated expressions and checks are built again.
#define _POSIX_C_SOURCE 200112L // clock_gettime under -std=c99 on glibc
#include "tinygen.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif

static double now_ms(void) {
#ifdef _WIN32
	LARGE_INTEGER c, f;
	QueryPerformanceCounter(&c);
	QueryPerformanceFrequency(&f);
	return (double)c.QuadPart*1e3/(double)f.QuadPart;
#else
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec*1e3 + t.tv_nsec/1e6;
#endif
}

static tyg_module *m;
static tyg_proc *p; // the open procedure
static const tyg_type *i64t, *f64t, *u8t, *ptrt;
static const tyg_type *i64s, *f64s, *u8s; // arrays, for the elements behind a pointer

static void check_at(int failed, int line) {
	if (failed) {
		fprintf(stderr, "bench_opt.c:%d: %s\n", line, tyg_error(m) ? tyg_error(m) : "failed");
		exit(1);
	}
}
#define check(x) check_at((x), __LINE__)

// Short names for the builder calls the kernels use most.
static tyg_val k(int64_t v) { return tyg_iconst(p, TYG_I64, v); }
static tyg_val bin(tyg_binop op, tyg_val a, tyg_val b) { return tyg_bin(p, op, a, b); }
static tyg_val add(tyg_val a, tyg_val b) { return bin(TYG_ADD, a, b); }
static tyg_val mul(tyg_val a, tyg_val b) { return bin(TYG_MUL, a, b); }
static tyg_val xor(tyg_val a, tyg_val b) { return bin(TYG_XOR, a, b); }
static tyg_val cmp(tyg_cond c, tyg_val a, tyg_val b) { return tyg_cmp(p, c, a, b); }

static tyg_local var(tyg_val init) {
	tyg_local l = tyg_local_typed(p, i64t, 0);
	tyg_store(p, tyg_at_local(l, 0), init);
	return l;
}
static tyg_val get(tyg_local l) { return tyg_load(p, TYG_I64, tyg_at_local(l, 0)); }
static void set(tyg_local l, tyg_val v) { tyg_store(p, tyg_at_local(l, 0), v); }
static void inc(tyg_local l, tyg_val v) { tyg_val old = get(l); set(l, add(old, v)); }

// The address of base[index].
static tyg_addr at(tyg_val base, const tyg_type *array, tyg_val index) {
	return tyg_at_index(p, tyg_at_val(base, 0), array, index);
}
static tyg_val elem(tyg_val base, tyg_val index) { return tyg_load(p, TYG_I64, at(base, i64s, index)); }
static tyg_val felem(tyg_val base, tyg_val index) { return tyg_load(p, TYG_F64, at(base, f64s, index)); }

// Field `f` of a record in a local.
static tyg_addr fld(tyg_local l, const tyg_type *rec, int f) { return tyg_at_field(tyg_at_local(l, 0), rec, f); }
static tyg_val fget(tyg_local l, const tyg_type *rec, int f) { return tyg_load(p, TYG_I64, fld(l, rec, f)); }

// for (i = 0; i < n; i++) { ... }
static tyg_local for_begin(tyg_val n) {
	tyg_local i = var(k(0));
	tyg_loop(p);
	tyg_if_not(p, cmp(TYG_SLT, get(i), n));
	tyg_break(p, 0);
	tyg_endif(p);
	return i;
}
static void for_end(tyg_local i) {
	inc(i, k(1));
	tyg_endloop(p);
}

static void break_if(tyg_val cond) {
	tyg_if(p, cond);
	tyg_break(p, 0);
	tyg_endif(p);
}

static tyg_sig *sig(const tyg_type *ret, const tyg_type *a, const tyg_type *b, const tyg_type *c, const tyg_type *d) {
	const tyg_type *ps[4] = {a, b, c, d};
	int n = 0;
	while (n < 4 && ps[n] != NULL) n++;
	return tyg_sig_new(m, ret, ps, n, 0);
}

static void begin(const char *name, unsigned flags, const tyg_sig *s) {
	p = tyg_proc_begin(m, tyg_symbol(m, name, TYG_SYM_FUNC | flags), s);
	check(p == NULL);
}
static void end(tyg_val result) {
	tyg_ret(p, result);
	check(tyg_proc_end(p));
}

static tyg_val call(const char *name, const tyg_sig *s, const tyg_arg *args, int n) {
	return tyg_call(p, s, tyg_direct(tyg_symbol(m, name, TYG_SYM_FUNC)), args, n, NULL, NULL);
}

// struct slice { int64_t *data; int64_t len; } s = {data, len}, slice = s;
// for (i = 0; i < slice.len; i++) sum += slice.data[i];
static void build_sum_slice(void) {
	static const char *const names[] = {"data", "len"};
	const tyg_field f[2] = {{ptrt, 0}, {i64t, 8}};
	const tyg_type *slice_t = tyg_type_record(m, 16, 8, f, 2);
	check(tyg_type_name(m, slice_t, "slice", names));
	begin("bench_sum_slice", TYG_SYM_GLOBAL, sig(i64t, ptrt, i64t, NULL, NULL));
	tyg_local s = tyg_local_typed(p, slice_t, 0), slice = tyg_local_typed(p, slice_t, 0);
	tyg_store(p, fld(s, slice_t, 0), tyg_param(p, 0));
	tyg_store(p, fld(s, slice_t, 1), tyg_param(p, 1));
	tyg_copy(p, tyg_at_type(tyg_at_local(slice, 0), slice_t), tyg_at_type(tyg_at_local(s, 0), slice_t), 16);
	tyg_local sum = var(k(0)), i = var(k(0));
	tyg_loop(p);
	tyg_val iv = get(i);
	break_if(cmp(TYG_SGE, iv, fget(slice, slice_t, 1)));
	tyg_val data = tyg_load(p, TYG_PTR, fld(slice, slice_t, 0));
	inc(sum, elem(data, get(i)));
	for_end(i);
	end(get(sum));
}

// for (i = 0; i < n; i++) sum += a[i] * b[i];
static void build_dot_f64(void) {
	begin("bench_dot_f64", TYG_SYM_GLOBAL, sig(f64t, ptrt, ptrt, i64t, NULL));
	tyg_local sum = tyg_local_typed(p, f64t, 0);
	tyg_store(p, tyg_at_local(sum, 0), tyg_fconst(p, TYG_F64, 0));
	tyg_local i = for_begin(tyg_param(p, 2));
	tyg_val a = felem(tyg_param(p, 0), get(i));
	tyg_val b = felem(tyg_param(p, 1), get(i));
	tyg_val old = tyg_load(p, TYG_F64, tyg_at_local(sum, 0));
	tyg_store(p, tyg_at_local(sum, 0), bin(TYG_FADD, old, bin(TYG_FMUL, a, b)));
	for_end(i);
	end(tyg_load(p, TYG_F64, tyg_at_local(sum, 0)));
}

// c = a * b for n x n matrices; returns the sum of (int64_t)c[i][j] * (i*n + j + 1).
static void build_matmul(void) {
	begin("bench_matmul", TYG_SYM_GLOBAL, sig(i64t, ptrt, ptrt, ptrt, i64t));
	tyg_val n = tyg_param(p, 3);
	tyg_local chk = var(k(0)), sum = tyg_local_typed(p, f64t, 0);
	tyg_local i = for_begin(n);
	tyg_local j = for_begin(n);
	tyg_store(p, tyg_at_local(sum, 0), tyg_fconst(p, TYG_F64, 0));
	tyg_local l = for_begin(n);
	tyg_val a = felem(tyg_param(p, 0), add(mul(get(i), n), get(l)));
	tyg_val b = felem(tyg_param(p, 1), add(mul(get(l), n), get(j)));
	tyg_val old = tyg_load(p, TYG_F64, tyg_at_local(sum, 0));
	tyg_store(p, tyg_at_local(sum, 0), bin(TYG_FADD, old, bin(TYG_FMUL, a, b)));
	for_end(l);
	tyg_addr dst = at(tyg_param(p, 2), f64s, add(mul(get(i), n), get(j)));
	tyg_store(p, dst, tyg_load(p, TYG_F64, tyg_at_local(sum, 0)));
	tyg_val cell = tyg_convert(p, TYG_FTOSI, TYG_I64, tyg_load(p, TYG_F64, tyg_at_local(sum, 0)));
	inc(chk, mul(cell, add(add(mul(get(i), n), get(j)), k(1))));
	for_end(j);
	for_end(i);
	end(get(chk));
}

// In-place heapsort, then the sum of arr[i] * (i + 1).
static void build_heapsort(void) {
	begin("bench_heapsort", TYG_SYM_GLOBAL, sig(i64t, ptrt, i64t, NULL, NULL));
	tyg_val arr = tyg_param(p, 0), n = tyg_param(p, 1);
	tyg_local start = var(bin(TYG_SDIV, n, k(2))), stop = var(n), root = var(k(0)), child = var(k(0));
	tyg_loop(p);
	break_if(cmp(TYG_SLE, get(stop), k(1)));
	// grow the heap from the middle down, then move its maximum to the end, one step a round
	tyg_if(p, cmp(TYG_SGT, get(start), k(0)));
	inc(start, k(-1));
	tyg_else(p);
	inc(stop, k(-1));
	tyg_val last = elem(arr, get(stop));
	tyg_val top = elem(arr, k(0));
	tyg_store(p, at(arr, i64s, get(stop)), top);
	tyg_store(p, at(arr, i64s, k(0)), last);
	tyg_endif(p);
	// sift down
	set(root, get(start));
	tyg_loop(p);
	set(child, add(mul(get(root), k(2)), k(1)));
	break_if(cmp(TYG_SGE, get(child), get(stop)));
	tyg_if(p, cmp(TYG_SLT, add(get(child), k(1)), get(stop)));
	tyg_val left = elem(arr, get(child));
	tyg_val right = elem(arr, add(get(child), k(1)));
	tyg_if(p, cmp(TYG_SLT, left, right));
	inc(child, k(1));
	tyg_endif(p);
	tyg_endif(p);
	tyg_val rv = elem(arr, get(root));
	tyg_val cv = elem(arr, get(child));
	break_if(cmp(TYG_SGE, rv, cv));
	tyg_store(p, at(arr, i64s, get(root)), cv);
	tyg_store(p, at(arr, i64s, get(child)), rv);
	set(root, get(child));
	tyg_endloop(p);
	tyg_endloop(p);
	tyg_local sum = var(k(0));
	tyg_local i = for_begin(n);
	inc(sum, mul(elem(arr, get(i)), add(get(i), k(1))));
	for_end(i);
	end(get(sum));
}

// for (pc = 0; pc < len; pc++) switch (code[pc]) { case 0..15: ...; default: ... }
static void build_switch_vm(void) {
	begin("bench_switch_vm", TYG_SYM_GLOBAL, sig(i64t, ptrt, i64t, i64t, NULL));
	tyg_val seed = tyg_param(p, 2);
	tyg_local r0 = var(seed), r1 = var(add(seed, k(1))), r2 = var(xor(seed, k(0x55))), r3 = var(k(0));
	tyg_local pc = for_begin(tyg_param(p, 1));
	tyg_val op = tyg_convert(p, TYG_ZEXT, TYG_I64, tyg_load(p, TYG_I8, at(tyg_param(p, 0), u8s, get(pc))));
	int64_t values[16];
	int cases[16];
	for (int i = 0; i < 16; i++) { values[i] = i; cases[i] = i; }
	tyg_switch(p, op, 16, values, cases, 16);
	tyg_case(p, 0);  set(r0, add(get(r0), get(r1)));
	tyg_case(p, 1);  set(r1, bin(TYG_SUB, get(r1), get(r2)));
	tyg_case(p, 2);  set(r2, xor(get(r2), get(r0)));
	tyg_case(p, 3);  set(r3, add(get(r3), get(r2)));
	tyg_case(p, 4);  set(r0, mul(get(r0), k(31)));
	tyg_case(p, 5);  set(r1, bin(TYG_SHL, get(r1), k(3)));
	tyg_case(p, 6);  set(r2, bin(TYG_ASHR, get(r2), k(1)));
	tyg_case(p, 7);  set(r3, xor(get(r3), get(pc)));
	tyg_case(p, 8);  set(r0, bin(TYG_OR, get(r0), k(1)));
	tyg_case(p, 9);  set(r1, bin(TYG_AND, get(r1), k(0xffffffffffff)));
	tyg_case(p, 10); set(r2, add(get(r2), k(0x9e37)));
	tyg_case(p, 11); set(r3, tyg_un(p, TYG_NEG, get(r3)));
	tyg_case(p, 12);
	tyg_val t = get(r0);
	set(r0, get(r3));
	set(r3, t);
	tyg_case(p, 13);
	set(r1, tyg_select(p, cmp(TYG_SLT, get(r1), get(r2)), get(r2), get(r1)));
	tyg_case(p, 14);
	tyg_if(p, cmp(TYG_NE, bin(TYG_AND, get(r0), k(1)), k(0)));
	inc(pc, k(1)); // skip the next instruction
	tyg_endif(p);
	tyg_case(p, 15); set(r2, tyg_un(p, TYG_NOT, get(r2)));
	tyg_default(p);  inc(r3, k(1));
	tyg_endswitch(p);
	for_end(pc);
	tyg_val lo = add(get(r0), mul(get(r1), k(3)));
	tyg_val hi = add(mul(get(r2), k(5)), mul(get(r3), k(7)));
	end(xor(lo, hi));
}

// A mixing loop full of divisions by constants; the first remainder is computed twice.
static void build_hash_divrem(void) {
	begin("bench_hash_divrem", TYG_SYM_GLOBAL, sig(i64t, i64t, i64t, NULL, NULL));
	tyg_local x = var(tyg_param(p, 1)), h = var(k(0));
	tyg_local i = for_begin(tyg_param(p, 0));
	set(x, add(mul(get(x), k(6364136223846793005)), get(i)));
	set(x, xor(get(x), bin(TYG_LSHR, get(x), k(29))));
	inc(h, bin(TYG_SREM, get(x), k(7)));
	set(h, xor(get(h), bin(TYG_SDIV, get(x), k(10))));
	inc(h, bin(TYG_SDIV, get(x), k(13)));
	inc(h, mul(bin(TYG_SREM, get(x), k(100)), bin(TYG_SREM, get(x), k(7))));
	set(h, xor(get(h), bin(TYG_UDIV, get(x), k(3))));
	inc(h, bin(TYG_UREM, get(x), k(11)));
	for_end(i);
	end(get(h));
}

// 24 and 32 byte records built, copied between temporaries, passed and returned by value.
static void build_struct_chain(void) {
	static const char *const names[] = {"a", "b", "c", "d"};
	const tyg_field f[4] = {{i64t, 0}, {i64t, 8}, {i64t, 16}, {i64t, 24}};
	const tyg_type *r3 = tyg_type_record(m, 24, 8, f, 3), *r4 = tyg_type_record(m, 32, 8, f, 4);
	check(tyg_type_name(m, r3, "triple", names));
	check(tyg_type_name(m, r4, "quad", names));
	tyg_sig *widen = sig(r4, r3, i64t, NULL, NULL);

	// quad helper_widen(triple t, int64_t x) { return (quad){t.a + x, t.b ^ t.a, t.c - x, t.a + t.c}; }
	begin("helper_widen", 0, widen);
	tyg_addr t = tyg_at_type(tyg_at_val(tyg_param(p, 0), 0), r3);
	tyg_val x = tyg_param(p, 1);
	tyg_val a = tyg_load(p, TYG_I64, tyg_at_field(t, r3, 0));
	tyg_val b = tyg_load(p, TYG_I64, tyg_at_field(t, r3, 1));
	tyg_val c = tyg_load(p, TYG_I64, tyg_at_field(t, r3, 2));
	tyg_local q = tyg_local_typed(p, r4, 0);
	tyg_store(p, fld(q, r4, 0), add(a, x));
	tyg_store(p, fld(q, r4, 1), xor(b, a));
	tyg_store(p, fld(q, r4, 2), bin(TYG_SUB, c, x));
	tyg_store(p, fld(q, r4, 3), add(a, c));
	tyg_ret_mem(p, tyg_at_type(tyg_at_local(q, 0), r4));
	check(tyg_proc_end(p));

	begin("bench_struct_chain", TYG_SYM_GLOBAL, sig(i64t, i64t, i64t, NULL, NULL));
	tyg_local acc = var(tyg_param(p, 1));
	tyg_local t1 = tyg_local_typed(p, r3, 0), t2 = tyg_local_typed(p, r3, 0), t3 = tyg_local_typed(p, r3, 0);
	tyg_local q1 = tyg_local_typed(p, r4, 0), q2 = tyg_local_typed(p, r4, 0);
	tyg_local i = for_begin(tyg_param(p, 0));
	tyg_store(p, fld(t1, r3, 0), get(acc));
	tyg_store(p, fld(t1, r3, 1), get(i));
	tyg_store(p, fld(t1, r3, 2), xor(get(acc), get(i)));
	tyg_copy(p, tyg_at_type(tyg_at_local(t2, 0), r3), tyg_at_type(tyg_at_local(t1, 0), r3), 24);
	tyg_copy(p, tyg_at_type(tyg_at_local(t3, 0), r3), tyg_at_type(tyg_at_local(t2, 0), r3), 24);
	tyg_addr result = tyg_at_type(tyg_at_local(q1, 0), r4);
	tyg_arg args[2];
	args[0] = tyg_arg_mem(tyg_at_type(tyg_at_local(t3, 0), r3));
	args[1] = tyg_arg_val(get(i));
	tyg_call(p, widen, tyg_direct(tyg_symbol(m, "helper_widen", TYG_SYM_FUNC)), args, 2, NULL, &result);
	tyg_copy(p, tyg_at_type(tyg_at_local(q2, 0), r4), tyg_at_type(tyg_at_local(q1, 0), r4), 32);
	tyg_val s1 = add(fget(q2, r4, 0), mul(fget(q2, r4, 1), k(3)));
	tyg_val s2 = xor(fget(q2, r4, 2), fget(q2, r4, 3));
	set(acc, add(add(s1, s2), fget(t2, r3, 1)));
	for_end(i);
	end(get(acc));
}

// for (i = 0; i < n; i++) h = helper_step(helper_mix(h, helper_clamp(arr[i], -1000, 1000)), i);
// helper_step is defined after its caller.
static void build_leaf_calls(void) {
	tyg_sig *s1 = sig(i64t, i64t, i64t, i64t, NULL), *s2 = sig(i64t, i64t, i64t, NULL, NULL);
	begin("helper_clamp", 0, s1); // x < lo ? lo : x > hi ? hi : x
	tyg_val x = tyg_param(p, 0), lo = tyg_param(p, 1), hi = tyg_param(p, 2);
	tyg_if(p, cmp(TYG_SLT, x, lo));
	tyg_ret(p, lo);
	tyg_endif(p);
	tyg_if(p, cmp(TYG_SGT, x, hi));
	tyg_ret(p, hi);
	tyg_endif(p);
	end(x);

	begin("helper_mix", 0, s2); // (h ^ x) * 0x100000001b3
	end(mul(xor(tyg_param(p, 0), tyg_param(p, 1)), k(0x100000001b3)));

	begin("bench_leaf_calls", TYG_SYM_GLOBAL, sig(i64t, ptrt, i64t, NULL, NULL));
	tyg_local h = var(k(1469598103));
	tyg_local i = for_begin(tyg_param(p, 1));
	tyg_arg args[3];
	args[0] = tyg_arg_val(elem(tyg_param(p, 0), get(i)));
	args[1] = tyg_arg_val(k(-1000));
	args[2] = tyg_arg_val(k(1000));
	args[1] = tyg_arg_val(call("helper_clamp", s1, args, 3));
	args[0] = tyg_arg_val(get(h));
	args[0] = tyg_arg_val(call("helper_mix", s2, args, 2));
	args[1] = tyg_arg_val(get(i));
	set(h, call("helper_step", s2, args, 2));
	for_end(i);
	end(get(h));

	begin("helper_step", 0, s2); // h + (h >> 7) + i
	tyg_val hv = tyg_param(p, 0);
	end(add(add(hv, bin(TYG_ASHR, hv, k(7))), tyg_param(p, 1)));
}

// (arr[i]*3 + i) ^ (arr[i] >> 2), with its own load of arr[i]
static tyg_val cse_expr(tyg_local i) {
	tyg_val x = elem(tyg_param(p, 0), get(i));
	tyg_val y = elem(tyg_param(p, 0), get(i));
	return xor(add(mul(x, k(3)), get(i)), bin(TYG_ASHR, y, k(2)));
}
// if (i >= n) trap; the loop condition already excludes it
static void range_check(tyg_local i) {
	tyg_if(p, cmp(TYG_SGE, get(i), tyg_param(p, 1)));
	tyg_trap(p);
	tyg_endif(p);
}
static void build_cse_dom(void) {
	begin("bench_cse_dom", TYG_SYM_GLOBAL, sig(i64t, ptrt, i64t, NULL, NULL));
	tyg_local acc = var(k(0));
	tyg_local i = for_begin(tyg_param(p, 1));
	range_check(i);
	inc(acc, cse_expr(i));
	tyg_if(p, cmp(TYG_SGT, elem(tyg_param(p, 0), get(i)), k(0)));
	range_check(i);
	set(acc, xor(get(acc), cse_expr(i)));
	tyg_if(p, cmp(TYG_SGT, elem(tyg_param(p, 0), get(i)), k(0))); // always true here
	inc(acc, mul(cse_expr(i), k(5)));
	tyg_else(p);
	inc(acc, k(12345));
	tyg_endif(p);
	tyg_else(p);
	range_check(i);
	inc(acc, bin(TYG_ASHR, cse_expr(i), k(1)));
	tyg_if(p, cmp(TYG_SGT, elem(tyg_param(p, 0), get(i)), k(0))); // always false here
	inc(acc, k(54321));
	tyg_endif(p);
	tyg_endif(p);
	range_check(i);
	set(acc, add(xor(get(acc), cse_expr(i)), elem(tyg_param(p, 0), get(i))));
	for_end(i);
	end(get(acc));
}

// nodes[4*id + (0 left, 1 right, 2 value)]; a child below 0 is none.
static tyg_val node(tyg_val nodes, tyg_val id, int field) { return elem(nodes, add(mul(id, k(4)), k(field))); }
static void build_tree_walk(void) {
	// if (id < 0 || depth <= 0) return 0; return value + sum(left, depth - 1) * 3 + sum(right, depth - 1);
	tyg_sig *s = sig(i64t, ptrt, i64t, i64t, NULL);
	begin("helper_tree_sum", 0, s);
	tyg_val nodes = tyg_param(p, 0), id = tyg_param(p, 1), depth = tyg_param(p, 2);
	tyg_if(p, cmp(TYG_SLT, id, k(0)));
	tyg_ret(p, k(0));
	tyg_endif(p);
	tyg_if(p, cmp(TYG_SLE, depth, k(0)));
	tyg_ret(p, k(0));
	tyg_endif(p);
	tyg_arg args[3];
	args[0] = tyg_arg_val(nodes);
	args[2] = tyg_arg_val(bin(TYG_SUB, depth, k(1)));
	args[1] = tyg_arg_val(node(nodes, id, 0));
	tyg_val left = call("helper_tree_sum", s, args, 3);
	args[1] = tyg_arg_val(node(nodes, id, 1));
	tyg_val right = call("helper_tree_sum", s, args, 3);
	end(add(node(nodes, id, 2), add(mul(left, k(3)), right)));

	// walk down by the bits of acc, sum a small subtree at each node, restart at the root
	begin("bench_tree_walk", TYG_SYM_GLOBAL, s);
	nodes = tyg_param(p, 0);
	tyg_local cur = var(tyg_param(p, 1)), acc = var(k(1));
	tyg_local i = for_begin(tyg_param(p, 2));
	args[0] = tyg_arg_val(nodes);
	args[1] = tyg_arg_val(get(cur));
	args[2] = tyg_arg_val(k(4));
	tyg_val sum = call("helper_tree_sum", s, args, 3);
	set(acc, add(mul(get(acc), k(31)), sum));
	tyg_if(p, cmp(TYG_NE, bin(TYG_AND, get(acc), k(8)), k(0)));
	set(cur, node(nodes, get(cur), 0));
	tyg_else(p);
	set(cur, node(nodes, get(cur), 1));
	tyg_endif(p);
	tyg_if(p, cmp(TYG_SLT, get(cur), k(0)));
	set(cur, tyg_param(p, 1));
	tyg_endif(p);
	for_end(i);
	end(get(acc));
}

int main(int argc, char **argv) {
	static const struct { const char *name; tyg_arch arch; tyg_os os; } targets[] = {
		{"linux-x64", TYG_ARCH_X64, TYG_OS_LINUX},
		{"linux-arm64", TYG_ARCH_ARM64, TYG_OS_LINUX},
		{"macos-arm64", TYG_ARCH_ARM64, TYG_OS_DARWIN},
		{"macos-x64", TYG_ARCH_X64, TYG_OS_DARWIN},
		{"windows", TYG_ARCH_X64, TYG_OS_WINDOWS},
	};
	static const struct { const char *name; tyg_opt opt; } levels[] = {
		{"fast", TYG_OPT_FAST}, {"o1", TYG_OPT_O1}, {"o2", TYG_OPT_O2}, {"o3", TYG_OPT_O3},
	};
	const char *target = argc > 2 ? argv[2] : "", *level = argc > 3 ? argv[3] : "o1";
	tyg_target t = tyg_host_target();
	size_t i = 0, l = 0;
	t.pic = 1;
	t.debug_info = TYG_DEBUG_NONE; // the C compilers it is timed against run without -g
	while (i < sizeof(targets)/sizeof(targets[0]) && strcmp(target, targets[i].name) != 0) i++;
	while (l < sizeof(levels)/sizeof(levels[0]) && strcmp(level, levels[l].name) != 0) l++;
	int known = 1;
	if (i < sizeof(targets)/sizeof(targets[0])) {
		t.arch = targets[i].arch;
		t.os = targets[i].os;
	} else if (strcmp(target, "c") == 0) {
		t.output = TYG_OUTPUT_C;
	} else {
		known = strcmp(target, "host") == 0;
	}
	if (!known || argc > 4 || l == sizeof(levels)/sizeof(levels[0])) {
		fprintf(stderr, "usage: bench_opt out host|linux-x64|linux-arm64|macos-arm64|macos-x64|windows|c [fast|o1|o2|o3]\n");
		return 2;
	}
	t.opt = levels[l].opt;

	double t0 = now_ms();
	m = tyg_module_new(t, "bench_opt.tg");
	if (m == NULL) { fprintf(stderr, "bench_opt: no module for %s\n", target); return 1; }
	i64t = tyg_type_scalar(m, TYG_I64);
	f64t = tyg_type_scalar(m, TYG_F64);
	u8t = tyg_type_int(m, TYG_I8, 0);
	ptrt = tyg_type_ptr(m);
	i64s = tyg_type_array(m, i64t, 1 << 16);
	f64s = tyg_type_array(m, f64t, 1 << 16);
	u8s = tyg_type_array(m, u8t, 1 << 16);
	build_sum_slice();
	build_dot_f64();
	build_matmul();
	build_heapsort();
	build_switch_vm();
	build_hash_divrem();
	build_struct_chain();
	build_leaf_calls();
	build_cse_dom();
	build_tree_walk();
	check(tyg_module_write(m, argv[1]));
	double t1 = now_ms();
	tyg_module_free(m);
	printf("bench_opt target %s opt %s compile_ms %.3f\n", target, level, t1 - t0);
	return 0;
}
