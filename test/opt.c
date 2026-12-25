// Code for the passes of TYG_OPT_O2 and TYG_OPT_O3 (src/opt.c, src/o3.c), one group of procedures
// per pass, and the inputs of bugs they had. opt_main.c runs it, and every level must give the same
// results.
//
//   cc -std=c99 -Iinclude test/opt.c src/tinygen.c -o opt
//   ./opt out.o linux-x64|linux-arm64|macos-arm64|macos-x64|windows [fast|o2|o3]
//
// There is no C output: a C switch cannot repeat a case value, as tg_opt_search does. Only
// tg_opt_switch has line numbers, which run.sh reads back: a tgOp_Loc first in a block would hide
// the bug tg_opt_ovf and tg_opt_cas are for.
#include "tinygen.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static tyg_module *m;
static const tyg_type *i32, *i64, *f64, *ptr;
static const tyg_type *pair, *dpair, *quad, *mixed; // struct Pair, DPair, Quad and Mixed of opt_main.c

static void check(int failed) {
	if (failed) {
		fprintf(stderr, "opt: %s\n", tyg_error(m) ? tyg_error(m) : "failed without an error");
		exit(1);
	}
}

static int parse_target(char const *name, tyg_target *t) {
	*t = (tyg_target){TYG_ARCH_X64, TYG_OS_LINUX, 1, 1, TYG_OUTPUT_OBJECT, 0, TYG_OPT_DEFAULT};
	if (strcmp(name, "linux-x64") == 0) return 1;
	if (strcmp(name, "windows") == 0) { t->os = TYG_OS_WINDOWS; return 1; }
	if (strcmp(name, "macos-x64") == 0) { t->os = TYG_OS_DARWIN; return 1; }
	t->arch = TYG_ARCH_ARM64;
	if (strcmp(name, "linux-arm64") == 0) return 1;
	if (strcmp(name, "macos-arm64") == 0) { t->os = TYG_OS_DARWIN; return 1; }
	return 0;
}

#define GLOBAL (TYG_SYM_FUNC | TYG_SYM_GLOBAL)
#define COUNT(a) ((int)(sizeof(a)/sizeof((a)[0])))

static tyg_sig *sig_of(const tyg_type *ret, const tyg_type *a, const tyg_type *b, const tyg_type *c, const tyg_type *d) {
	const tyg_type *params[4];
	int n = 0;
	params[0] = a; params[1] = b; params[2] = c; params[3] = d;
	while (n < 4 && params[n] != NULL) n++;
	return tyg_sig_new(m, ret, params, n, 0);
}

static tyg_proc *begin(const char *name, unsigned flags, const tyg_sig *sig) {
	tyg_proc *p = tyg_proc_begin(m, tyg_symbol(m, name, flags), sig);
	check(p == NULL);
	return p;
}

static tyg_val k64(tyg_proc *p, int64_t v) { return tyg_iconst(p, TYG_I64, v); }
static tyg_val k32(tyg_proc *p, int64_t v) { return tyg_iconst(p, TYG_I32, v); }
static tyg_val add(tyg_proc *p, tyg_val a, tyg_val b) { return tyg_bin(p, TYG_ADD, a, b); }
static tyg_val mul(tyg_proc *p, tyg_val a, tyg_val b) { return tyg_bin(p, TYG_MUL, a, b); }
static tyg_val at64(tyg_proc *p, tyg_local l, int64_t off) { return tyg_load(p, TYG_I64, tyg_at_local(l, off)); }

// a scalar local that starts as v
static tyg_local var(tyg_proc *p, int size, tyg_val v) {
	tyg_local l = tyg_local_new(p, size, size);
	tyg_store(p, tyg_at_local(l, 0), v);
	return l;
}
// l += v
static void bump(tyg_proc *p, tyg_scalar t, tyg_local l, tyg_val v) {
	tyg_store(p, tyg_at_local(l, 0), add(p, tyg_load(p, t, tyg_at_local(l, 0)), v));
}
// leaves the innermost loop unless a <cc> b
static void loop_while(tyg_proc *p, tyg_cond cc, tyg_val a, tyg_val b) {
	tyg_if_not(p, tyg_cmp(p, cc, a, b));
	tyg_break(p, 0);
	tyg_endif(p);
}

////////////////////////////////////////////////////////////////
// Bugs that were
////////////////////////////////////////////////////////////////

// An i8 load first in its block, and later a flag that only a widening reads. The x86-64 lowering
// took the flag for the load. The loop keeps the load first, since a block with one way in joins the
// one before it.
// void tg_opt_ovf(long long a, long long b, struct Flag *q) {
//   do { c = q->count; q->value = a + b; q->flags += overflowed; q->count = c - 1; } while (c - 1 != 0);
// }
// tg_opt_cas is the same with a compare and swap of q->value from a to b.
static void build_flag(const char *name, int cas) {
	tyg_proc *p = begin(name, GLOBAL, sig_of(tyg_type_void(m), i64, i64, ptr, NULL));
	tyg_val a = tyg_param(p, 0), b = tyg_param(p, 1), q = tyg_param(p, 2), flag = 0;
	tyg_loop(p);
	tyg_val c = tyg_load(p, TYG_I8, tyg_at_val(q, 0)), value = 0;
	if (cas) tyg_atomic_cas(p, tyg_at_val(q, 8), a, b, &flag);
	else value = tyg_bin_ovf(p, TYG_SADD_OVF, a, b, &flag);
	tyg_val wide = tyg_convert(p, TYG_ZEXT, TYG_I32, flag); // no store between the load and this
	if (!cas) tyg_store(p, tyg_at_val(q, 8), value);
	tyg_store(p, tyg_at_val(q, 16), add(p, tyg_load(p, TYG_I32, tyg_at_val(q, 16)), wide));
	tyg_val left = add(p, c, tyg_iconst(p, TYG_I8, -1));
	tyg_store(p, tyg_at_val(q, 0), left);
	loop_while(p, TYG_NE, left, tyg_iconst(p, TYG_I8, 0));
	tyg_endloop(p);
	tyg_ret_void(p);
	check(tyg_proc_end(p));
}

// A counted loop whose body has a cycle with two ways in, which no natural loop covers: it must not
// be unrolled. opt_main.c has the C.
static void build_irr(void) {
	tyg_proc *p = begin("tg_opt_irr", GLOBAL, sig_of(i64, i64, NULL, NULL, NULL));
	tyg_local i = var(p, 8, k64(p, 0)), r = var(p, 8, k64(p, 0)), s = var(p, 8, k64(p, 0));
	tyg_block head = tyg_block_new(p), body = tyg_block_new(p), a = tyg_block_new(p), b = tyg_block_new(p);
	tyg_block latch = tyg_block_new(p), done = tyg_block_new(p);
	tyg_jump(p, head);
	tyg_block_set(p, head);
	tyg_branch(p, tyg_cmp(p, TYG_SLT, at64(p, i, 0), tyg_param(p, 0)), body, done);
	tyg_block_set(p, body);
	tyg_branch(p, tyg_convert(p, TYG_TRUNC, TYG_I8, tyg_bin(p, TYG_AND, at64(p, r, 0), k64(p, 1))), a, b);
	tyg_block_set(p, a);
	bump(p, TYG_I64, s, k64(p, 1));
	tyg_jump(p, b);
	tyg_block_set(p, b);
	bump(p, TYG_I64, i, k64(p, 1));
	bump(p, TYG_I64, r, k64(p, 1));
	tyg_branch(p, tyg_cmp(p, TYG_NE, tyg_bin(p, TYG_UREM, at64(p, r, 0), k64(p, 3)), k64(p, 0)), a, latch);
	tyg_block_set(p, latch);
	tyg_jump(p, head);
	tyg_block_set(p, done);
	tyg_ret(p, add(p, mul(p, at64(p, i, 0), k64(p, 1000)), at64(p, s, 0)));
	check(tyg_proc_end(p));
}

// static struct Quad make_quad(long long x) { return (struct Quad){x, x + 1, x + 2, x + 3}; }
static tyg_sig *quad_sig;
static tyg_sym make_quad;
static void build_make_quad(void) {
	quad_sig = sig_of(quad, i64, NULL, NULL, NULL);
	make_quad = tyg_symbol(m, "make_quad", TYG_SYM_FUNC);
	tyg_proc *p = begin("make_quad", TYG_SYM_FUNC, quad_sig);
	tyg_local l = tyg_local_new(p, 32, 8);
	for (int i = 0; i < 4; i++) tyg_store(p, tyg_at_local(l, 8*i), add(p, tyg_param(p, 0), k64(p, i)));
	tyg_ret_mem(p, tyg_at_local(l, 0));
	check(tyg_proc_end(p));
}

// for (i = 0; i < n; i++) { const struct Quad x = make_quad(i); s += x.b; } return s;
// Once make_quad is inlined its stores are this procedure's own, and x no longer immutable.
static void build_immutable(const char *name, int align) {
	tyg_proc *p = begin(name, GLOBAL, sig_of(i64, i64, NULL, NULL, NULL));
	tyg_local x = tyg_local_new(p, 32, align), i = var(p, 8, k64(p, 0)), s = var(p, 8, k64(p, 0));
	tyg_local_set_aliasing(p, x, TYG_LOCAL_IMMUTABLE);
	tyg_loop(p);
	loop_while(p, TYG_SLT, at64(p, i, 0), tyg_param(p, 0));
	tyg_addr result = tyg_at_local(x, 0);
	tyg_arg arg = tyg_arg_val(at64(p, i, 0));
	tyg_call(p, quad_sig, tyg_direct(make_quad), &arg, 1, NULL, &result);
	bump(p, TYG_I64, s, at64(p, x, 8));
	bump(p, TYG_I64, i, k64(p, 1));
	tyg_endloop(p);
	tyg_ret(p, at64(p, s, 0));
	check(tyg_proc_end(p));
}

// long long name(long long a) calls a procedure that takes (long long, struct Pair) or
// (long long, long long) as if it were `long long (long long, ...)`.
static void build_as_variadic(const char *name, const char *callee, int aggregate) {
	const tyg_type *second = aggregate ? pair : i64;
	tyg_proc *p = begin(callee, TYG_SYM_FUNC, sig_of(i64, i64, second, NULL, NULL));
	tyg_val b = tyg_param(p, 1);
	if (aggregate) b = add(p, mul(p, tyg_load(p, TYG_I64, tyg_at_val(b, 0)), k64(p, 10)), tyg_load(p, TYG_I64, tyg_at_val(b, 8)));
	tyg_ret(p, add(p, mul(p, tyg_param(p, 0), k64(p, 100)), b));
	check(tyg_proc_end(p));

	tyg_sig *variadic = tyg_sig_new(m, i64, &i64, 1, TYG_SIG_VARIADIC);
	p = begin(name, GLOBAL, sig_of(i64, i64, NULL, NULL, NULL));
	tyg_local l = tyg_local_new(p, 16, 8);
	tyg_store(p, tyg_at_local(l, 0), k64(p, 5));
	tyg_store(p, tyg_at_local(l, 8), k64(p, 7));
	tyg_arg args[2];
	args[0] = tyg_arg_val(tyg_param(p, 0));
	args[1] = aggregate ? tyg_arg_mem(tyg_at_local(l, 0)) : tyg_arg_val(k64(p, 57));
	tyg_ret(p, tyg_call(p, variadic, tyg_direct(tyg_symbol(m, callee, TYG_SYM_FUNC)), args, 2, &second, NULL));
	check(tyg_proc_end(p));
}

// static long long call_vsum(long long a) { return opt_vsum(3, a, 2.5, a + 1); }
// long long tg_opt_calls_vsum(long long a) { return call_vsum(a) + call_vsum(a + 10); }
static void build_calls_variadic(void) {
	const tyg_type *types[3];
	tyg_sig *sig = sig_of(i64, i64, NULL, NULL, NULL);
	tyg_sig *vsum = tyg_sig_new(m, i64, &i32, 1, TYG_SIG_VARIADIC);
	tyg_proc *p = begin("call_vsum", TYG_SYM_FUNC, sig);
	types[0] = types[2] = i64;
	types[1] = f64;
	tyg_arg args[4];
	args[0] = tyg_arg_val(k32(p, 3));
	args[1] = tyg_arg_val(tyg_param(p, 0));
	args[2] = tyg_arg_val(tyg_fconst(p, TYG_F64, 2.5));
	args[3] = tyg_arg_val(add(p, tyg_param(p, 0), k64(p, 1)));
	tyg_ret(p, tyg_call(p, vsum, tyg_direct(tyg_symbol(m, "opt_vsum", GLOBAL)), args, 4, types, NULL));
	check(tyg_proc_end(p));

	p = begin("tg_opt_calls_vsum", GLOBAL, sig);
	tyg_callee callee = tyg_direct(tyg_symbol(m, "call_vsum", TYG_SYM_FUNC));
	args[0] = tyg_arg_val(tyg_param(p, 0));
	args[1] = tyg_arg_val(add(p, tyg_param(p, 0), k64(p, 10)));
	tyg_val x = tyg_call(p, sig, callee, &args[0], 1, NULL, NULL);
	tyg_ret(p, add(p, x, tyg_call(p, sig, callee, &args[1], 1, NULL, NULL)));
	check(tyg_proc_end(p));
}

// A switch on line 10, whose cases return x*(100 + i) on lines 20 to 27. The compares of the binary
// search are the only ones of the procedure, and run.sh checks that each is on line 10.
static void build_switch(void) {
	tyg_file file = tyg_debug_file(m, "opt.tg");
	tyg_proc *p = begin("tg_opt_switch", GLOBAL, sig_of(i64, i64, NULL, NULL, NULL));
	tyg_debug_proc(p, "tg_opt_switch", NULL, file, 9);
	int64_t values[8];
	tyg_block targets[8];
	for (int i = 0; i < 8; i++) {
		values[i] = 7*i + 3;
		targets[i] = tyg_block_new(p);
	}
	tyg_block def = tyg_block_new(p);
	tyg_loc(p, file, 10, 1);
	tyg_branch_table(p, tyg_param(p, 0), 8, values, targets, def);
	for (int i = 0; i < 8; i++) {
		tyg_block_set(p, targets[i]);
		tyg_loc(p, file, 20 + i, 1);
		tyg_ret(p, mul(p, tyg_param(p, 0), k64(p, 100 + i)));
	}
	tyg_block_set(p, def);
	tyg_loc(p, file, 30, 1);
	tyg_ret(p, k64(p, -1));
	check(tyg_proc_end(p));
}

////////////////////////////////////////////////////////////////
// Small aggregates split into scalars
////////////////////////////////////////////////////////////////

// long long tg_opt_split(long long a, int b, double c): a struct Mixed {a, b, c} goes through a chain
// of copies, with a field changed between two of them, and its last field is read as an integer too.
static void build_split(void) {
	tyg_proc *p = begin("tg_opt_split", GLOBAL, sig_of(i64, i64, i32, f64, NULL));
	tyg_local l[4];
	for (int i = 0; i < 4; i++) l[i] = tyg_local_typed(p, mixed, 0);
	tyg_store(p, tyg_at_local(l[0], 0), tyg_param(p, 0));
	tyg_store(p, tyg_at_local(l[0], 8), tyg_param(p, 1));
	tyg_store(p, tyg_at_local(l[0], 16), tyg_param(p, 2));
	tyg_copy(p, tyg_at_local(l[1], 0), tyg_at_local(l[0], 0), 24);
	tyg_store(p, tyg_at_local(l[0], 0), k64(p, -1)); // the copies keep the old value
	tyg_copy(p, tyg_at_local(l[2], 0), tyg_at_local(l[1], 0), 24);
	tyg_store(p, tyg_at_local(l[2], 8), add(p, tyg_load(p, TYG_I32, tyg_at_local(l[2], 8)), k32(p, 1)));
	tyg_copy(p, tyg_at_local(l[3], 0), tyg_at_local(l[2], 0), 24);
	tyg_val r = add(p, at64(p, l[3], 0), mul(p, tyg_convert(p, TYG_SEXT, TYG_I64, tyg_load(p, TYG_I32, tyg_at_local(l[3], 8))), k64(p, 1000)));
	r = add(p, r, tyg_convert(p, TYG_FTOSI, TYG_I64, tyg_load(p, TYG_F64, tyg_at_local(l[3], 16))));
	r = tyg_bin(p, TYG_XOR, r, at64(p, l[1], 16));
	tyg_ret(p, add(p, r, tyg_convert(p, TYG_SEXT, TYG_I64, tyg_load(p, TYG_I32, tyg_at_local(l[1], 8)))));
	check(tyg_proc_end(p));
}

// double tg_opt_float_arg(double a, double b): opt_dpair((struct DPair){a, b}) + opt_dpair of a copy
// with its fields swapped
static void build_float_arg(void) {
	tyg_sig *sig = sig_of(f64, dpair, NULL, NULL, NULL);
	tyg_callee callee = tyg_direct(tyg_symbol(m, "opt_dpair", GLOBAL));
	tyg_proc *p = begin("tg_opt_float_arg", GLOBAL, sig_of(f64, f64, f64, NULL, NULL));
	tyg_local x = tyg_local_new(p, 16, 8), y = tyg_local_new(p, 16, 8);
	tyg_store(p, tyg_at_local(x, 0), tyg_param(p, 0));
	tyg_store(p, tyg_at_local(x, 8), tyg_param(p, 1));
	tyg_copy(p, tyg_at_local(y, 0), tyg_at_local(x, 8), 8);
	tyg_copy(p, tyg_at_local(y, 8), tyg_at_local(x, 0), 8);
	tyg_arg ax = tyg_arg_mem(tyg_at_local(x, 0)), ay = tyg_arg_mem(tyg_at_local(y, 0));
	tyg_val r = tyg_call(p, sig, callee, &ax, 1, NULL, NULL);
	tyg_ret(p, tyg_bin(p, TYG_FADD, r, tyg_call(p, sig, callee, &ay, 1, NULL, NULL)));
	check(tyg_proc_end(p));
}

////////////////////////////////////////////////////////////////
// Reused values, implied branches, divisions
////////////////////////////////////////////////////////////////

// long long tg_opt_reuse(long long *a, long long *b, long long x):
//   s = *a * x + *a * x; *b = s; s += *a * x;   -- *a is read again, b may be a
//   if (x > 0) s += *a * x; else *a = 5;
//   return s + *a * x;                          -- one path to here wrote *a
static void build_reuse(void) {
	tyg_proc *p = begin("tg_opt_reuse", GLOBAL, sig_of(i64, ptr, ptr, i64, NULL));
	tyg_addr a = tyg_at_val(tyg_param(p, 0), 0);
	tyg_val x = tyg_param(p, 2);
	tyg_val once = mul(p, tyg_load(p, TYG_I64, a), x), twice = mul(p, tyg_load(p, TYG_I64, a), x);
	tyg_local s = var(p, 8, add(p, once, twice));
	tyg_store(p, tyg_at_val(tyg_param(p, 1), 0), at64(p, s, 0));
	bump(p, TYG_I64, s, mul(p, tyg_load(p, TYG_I64, a), x));
	tyg_if(p, tyg_cmp(p, TYG_SGT, x, k64(p, 0)));
	bump(p, TYG_I64, s, mul(p, tyg_load(p, TYG_I64, a), x));
	tyg_else(p);
	tyg_store(p, a, k64(p, 5));
	tyg_endif(p);
	tyg_ret(p, add(p, at64(p, s, 0), mul(p, tyg_load(p, TYG_I64, a), x)));
	check(tyg_proc_end(p));
}

// int name(long long a, long long b): in each part of `if (a < b) else if (a == b) else` every
// compare of a and b, with the operands both ways round, sets a bit. The outer tests imply those of
// their own signedness, and must not decide the others.
static void build_implied(const char *name, tyg_cond less) {
	static const tyg_cond conds[10] = {
		TYG_EQ, TYG_NE, TYG_SLT, TYG_SLE, TYG_SGT, TYG_SGE, TYG_ULT, TYG_ULE, TYG_UGT, TYG_UGE,
	};
	tyg_proc *p = begin(name, GLOBAL, sig_of(i32, i64, i64, NULL, NULL));
	tyg_val a = tyg_param(p, 0), b = tyg_param(p, 1);
	tyg_local bits = var(p, 4, k32(p, 0));
	for (int part = 0; part < 3; part++) {
		if (part < 2) tyg_if(p, tyg_cmp(p, part == 0 ? less : TYG_EQ, a, b));
		for (int i = 0; i < 20; i++) {
			tyg_if(p, i < 10 ? tyg_cmp(p, conds[i], a, b) : tyg_cmp(p, conds[i-10], b, a));
			bump(p, TYG_I32, bits, k32(p, (int64_t)1 << i));
			tyg_endif(p);
		}
		if (part < 2) tyg_else(p);
	}
	tyg_endif(p);
	tyg_endif(p);
	tyg_ret(p, tyg_load(p, TYG_I32, tyg_at_local(bits, 0)));
	check(tyg_proc_end(p));
}

// The divisors, which opt_main.c reads from the object: 0 ends them.
static const int64_t divisors[] = {
	1, 2, 3, 5, 6, 7, 10, 11, 25, 64, 100, 125, 127, 128, 255, 641, 1000, 32768, 65535, 1000000007,
	INT32_MAX, (int64_t)INT32_MAX + 1, UINT32_MAX, 6700417, (int64_t)1 << 62, INT64_MAX, INT64_MIN,
	-2, -3, -5, -7, -10, -64, -128, -1000, -32768, INT32_MIN, -INT64_MAX, 0,
};

// void name(T n, long long *out): out[2*i] = n / (T)divisors[i], out[2*i + 1] = n % (T)divisors[i].
// It leaves out a divisor that is 0 in T, and -1, whose division may trap.
static void build_divide(const char *name, tyg_scalar t, int bits, int is_signed) {
	tyg_proc *p = begin(name, GLOBAL, sig_of(tyg_type_void(m), tyg_type_int(m, t, is_signed), ptr, NULL, NULL));
	tyg_conv widen = is_signed ? TYG_SEXT : TYG_ZEXT;
	uint64_t mask = bits == 64 ? ~(uint64_t)0 : ((uint64_t)1 << bits) - 1;
	for (int i = 0; divisors[i] != 0; i++) {
		uint64_t low = (uint64_t)divisors[i] & mask;
		if (low == 0 || (is_signed && low == mask)) continue;
		tyg_val d = tyg_iconst(p, t, divisors[i]);
		tyg_val q = tyg_bin(p, is_signed ? TYG_SDIV : TYG_UDIV, tyg_param(p, 0), d);
		tyg_val r = tyg_bin(p, is_signed ? TYG_SREM : TYG_UREM, tyg_param(p, 0), d);
		if (bits < 64) {
			q = tyg_convert(p, widen, TYG_I64, q);
			r = tyg_convert(p, widen, TYG_I64, r);
		}
		tyg_store(p, tyg_at_val(tyg_param(p, 1), 16*i), q);
		tyg_store(p, tyg_at_val(tyg_param(p, 1), 16*i + 8), r);
	}
	tyg_ret_void(p);
	check(tyg_proc_end(p));
}

////////////////////////////////////////////////////////////////
// Loop invariants
////////////////////////////////////////////////////////////////

// long long tg_opt_invariant(long long a, long long b, long long n):
//   long long l[6]; l[1] = a; l[2] = b;       -- too large to split: its loads stay loads
//   for (i = 0; i < n; i++) { s += (a*b ^ 3) + l[1]; s ^= l[2]; l[2] += i; }
//   return s + l[2];
// a*b and the load of l[1] may leave the loop, the load of l[2] may not.
static void build_invariant(void) {
	tyg_proc *p = begin("tg_opt_invariant", GLOBAL, sig_of(i64, i64, i64, i64, NULL));
	tyg_val a = tyg_param(p, 0), b = tyg_param(p, 1);
	tyg_local l = tyg_local_new(p, 48, 8), kept = tyg_local_new(p, 48, 8);
	tyg_local i = var(p, 8, k64(p, 0)), s = var(p, 8, k64(p, 0));
	tyg_store(p, tyg_at_local(kept, 8), a);
	tyg_store(p, tyg_at_local(l, 16), b);
	tyg_loop(p);
	loop_while(p, TYG_SLT, at64(p, i, 0), tyg_param(p, 2));
	bump(p, TYG_I64, s, add(p, tyg_bin(p, TYG_XOR, mul(p, a, b), k64(p, 3)), at64(p, kept, 8)));
	tyg_store(p, tyg_at_local(s, 0), tyg_bin(p, TYG_XOR, at64(p, s, 0), at64(p, l, 16)));
	tyg_store(p, tyg_at_local(l, 16), add(p, at64(p, l, 16), at64(p, i, 0)));
	bump(p, TYG_I64, i, k64(p, 1));
	tyg_endloop(p);
	tyg_ret(p, add(p, at64(p, s, 0), at64(p, l, 16)));
	check(tyg_proc_end(p));
}

// for (i = 0; i < n; i++) s += a / b; return s;   -- with n of 0, b may be 0
static void build_invariant_div(void) {
	tyg_proc *p = begin("tg_opt_invariant_div", GLOBAL, sig_of(i64, i64, i64, i64, NULL));
	tyg_local i = var(p, 8, k64(p, 0)), s = var(p, 8, k64(p, 0));
	tyg_loop(p);
	loop_while(p, TYG_SLT, at64(p, i, 0), tyg_param(p, 2));
	bump(p, TYG_I64, s, tyg_bin(p, TYG_SDIV, tyg_param(p, 0), tyg_param(p, 1)));
	bump(p, TYG_I64, i, k64(p, 1));
	tyg_endloop(p);
	tyg_ret(p, at64(p, s, 0));
	check(tyg_proc_end(p));
}

////////////////////////////////////////////////////////////////
// Switches as a binary search
////////////////////////////////////////////////////////////////

// The cases, which opt_main.c reads from the object. A value that is there twice goes to the first.
static const int64_t cases[] = {
	INT64_MAX, -1, 0, 1, INT64_MIN, 5, -1, INT32_MIN, INT32_MAX, 5, INT64_MIN + 1, 100, 5, UINT32_MAX,
	-100, INT64_MAX - 1, 0, 101,
};

// long long name(T x) { switch (x) { case (T)cases[i]: return i; } return -1; }
static void build_search(const char *name, tyg_scalar t) {
	tyg_proc *p = begin(name, GLOBAL, sig_of(i64, tyg_type_int(m, t, 1), NULL, NULL, NULL));
	tyg_block targets[COUNT(cases)], def;
	for (int i = 0; i < COUNT(cases); i++) targets[i] = tyg_block_new(p);
	def = tyg_block_new(p);
	tyg_branch_table(p, tyg_param(p, 0), COUNT(cases), cases, targets, def);
	for (int i = 0; i < COUNT(cases); i++) {
		tyg_block_set(p, targets[i]);
		tyg_ret(p, k64(p, i));
	}
	tyg_block_set(p, def);
	tyg_ret(p, k64(p, -1));
	check(tyg_proc_end(p));
}

static void build_tables(void) {
	int64_t count = COUNT(cases);
	check(tyg_data(m, tyg_symbol(m, "tg_opt_divisors", TYG_SYM_GLOBAL), TYG_SECTION_DATA, divisors, sizeof divisors, 8));
	check(tyg_data(m, tyg_symbol(m, "tg_opt_cases", TYG_SYM_GLOBAL), TYG_SECTION_DATA, cases, sizeof cases, 8));
	check(tyg_data(m, tyg_symbol(m, "tg_opt_case_count", TYG_SYM_GLOBAL), TYG_SECTION_DATA, &count, 8, 8));
}

////////////////////////////////////////////////////////////////
// Inlining
////////////////////////////////////////////////////////////////

// long long tg_opt_late(long long x) { return late(x) * late(x + 1); }, with late defined after it:
// static long long late(long long x) { if (x < 0) return -x; return x + 7; }
static void build_late(void) {
	tyg_sig *sig = sig_of(i64, i64, NULL, NULL, NULL);
	tyg_callee late = tyg_direct(tyg_symbol(m, "late", TYG_SYM_FUNC));
	tyg_proc *p = begin("tg_opt_late", GLOBAL, sig);
	tyg_arg x = tyg_arg_val(tyg_param(p, 0)), y = tyg_arg_val(add(p, tyg_param(p, 0), k64(p, 1)));
	tyg_val r = tyg_call(p, sig, late, &x, 1, NULL, NULL);
	tyg_ret(p, mul(p, r, tyg_call(p, sig, late, &y, 1, NULL, NULL)));
	check(tyg_proc_end(p));

	p = begin("late", TYG_SYM_FUNC, sig);
	tyg_if(p, tyg_cmp(p, TYG_SLT, tyg_param(p, 0), k64(p, 0)));
	tyg_ret(p, tyg_un(p, TYG_NEG, tyg_param(p, 0)));
	tyg_endif(p);
	tyg_ret(p, add(p, tyg_param(p, 0), k64(p, 7)));
	check(tyg_proc_end(p));
}

// static struct Quad turn(struct Quad v, long long k): {v.b, v.c, v.d, v.a + k}, and v is changed
// before the result is made. void tg_opt_turn(struct Quad *q, long long k) { *q = turn(*q, k); }
// long long tg_opt_byval(struct Quad *q, long long k) { t = turn(*q, k); return t.d * 10 + q->a; }
// Quad goes by value in the caller's memory on System V, and by a pointer to a copy elsewhere.
static void build_turn(void) {
	tyg_sig *sig = sig_of(quad, quad, i64, NULL, NULL);
	tyg_proc *p = begin("turn", TYG_SYM_FUNC, sig);
	tyg_val v = tyg_param(p, 0);
	tyg_local r = tyg_local_new(p, 32, 8);
	tyg_store(p, tyg_at_val(v, 0), add(p, tyg_load(p, TYG_I64, tyg_at_val(v, 0)), tyg_param(p, 1)));
	for (int i = 0; i < 4; i++) tyg_store(p, tyg_at_local(r, 8*i), tyg_load(p, TYG_I64, tyg_at_val(v, 8*((i + 1)%4))));
	tyg_ret_mem(p, tyg_at_local(r, 0));
	check(tyg_proc_end(p));

	tyg_callee turn = tyg_direct(tyg_symbol(m, "turn", TYG_SYM_FUNC));
	p = begin("tg_opt_turn", GLOBAL, sig_of(tyg_type_void(m), ptr, i64, NULL, NULL));
	tyg_addr q = tyg_at_val(tyg_param(p, 0), 0);
	tyg_arg args[2];
	args[0] = tyg_arg_mem(q);
	args[1] = tyg_arg_val(tyg_param(p, 1));
	tyg_call(p, sig, turn, args, 2, NULL, &q);
	tyg_ret_void(p);
	check(tyg_proc_end(p));

	p = begin("tg_opt_byval", GLOBAL, sig_of(i64, ptr, i64, NULL, NULL));
	tyg_local t = tyg_local_new(p, 32, 8);
	tyg_addr result = tyg_at_local(t, 0);
	args[0] = tyg_arg_mem(tyg_at_val(tyg_param(p, 0), 0));
	args[1] = tyg_arg_val(tyg_param(p, 1));
	tyg_call(p, sig, turn, args, 2, NULL, &result);
	tyg_ret(p, add(p, mul(p, at64(p, t, 24), k64(p, 10)), tyg_load(p, TYG_I64, tyg_at_val(tyg_param(p, 0), 0))));
	check(tyg_proc_end(p));
}

// static struct Pair swap(struct Pair v) { return (struct Pair){v.b, v.a}; }
// long long tg_opt_swap(long long a, long long b) { v = {a, b}; v = swap(v); return v.a - 3*v.b; }
static void build_swap(void) {
	tyg_sig *sig = sig_of(pair, pair, NULL, NULL, NULL);
	tyg_proc *p = begin("swap", TYG_SYM_FUNC, sig);
	tyg_local r = tyg_local_new(p, 16, 8);
	tyg_store(p, tyg_at_local(r, 0), tyg_load(p, TYG_I64, tyg_at_val(tyg_param(p, 0), 8)));
	tyg_store(p, tyg_at_local(r, 8), tyg_load(p, TYG_I64, tyg_at_val(tyg_param(p, 0), 0)));
	tyg_ret_mem(p, tyg_at_local(r, 0));
	check(tyg_proc_end(p));

	p = begin("tg_opt_swap", GLOBAL, sig_of(i64, i64, i64, NULL, NULL));
	tyg_local v = tyg_local_new(p, 16, 8);
	tyg_addr at = tyg_at_local(v, 0);
	tyg_store(p, at, tyg_param(p, 0));
	tyg_store(p, tyg_at_local(v, 8), tyg_param(p, 1));
	tyg_arg arg = tyg_arg_mem(at);
	tyg_call(p, sig, tyg_direct(tyg_symbol(m, "swap", TYG_SYM_FUNC)), &arg, 1, NULL, &at);
	tyg_ret(p, tyg_bin(p, TYG_SUB, at64(p, v, 0), mul(p, at64(p, v, 8), k64(p, 3))));
	check(tyg_proc_end(p));
}

// static long long fib(long long n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
// long long tg_opt_fib(long long n) { return fib(n) + 1; }
static void build_fib(void) {
	tyg_sig *sig = sig_of(i64, i64, NULL, NULL, NULL);
	tyg_callee fib = tyg_direct(tyg_symbol(m, "fib", TYG_SYM_FUNC));
	tyg_proc *p = begin("fib", TYG_SYM_FUNC, sig);
	tyg_val n = tyg_param(p, 0);
	tyg_if(p, tyg_cmp(p, TYG_SLT, n, k64(p, 2)));
	tyg_ret(p, n);
	tyg_endif(p);
	tyg_arg x = tyg_arg_val(add(p, n, k64(p, -1))), y = tyg_arg_val(add(p, n, k64(p, -2)));
	tyg_val r = tyg_call(p, sig, fib, &x, 1, NULL, NULL);
	tyg_ret(p, add(p, r, tyg_call(p, sig, fib, &y, 1, NULL, NULL)));
	check(tyg_proc_end(p));

	p = begin("tg_opt_fib", GLOBAL, sig);
	x = tyg_arg_val(tyg_param(p, 0));
	tyg_ret(p, add(p, tyg_call(p, sig, fib, &x, 1, NULL, NULL), k64(p, 1)));
	check(tyg_proc_end(p));
}

// A weak opt_weak that returns 1, where opt_main.c defines the one that returns 2 and wins.
// int tg_opt_weak(void) { return opt_weak() * 10; }
static void build_weak(void) {
	tyg_sig *sig = sig_of(i32, NULL, NULL, NULL, NULL);
	tyg_proc *p = begin("opt_weak", GLOBAL | TYG_SYM_WEAK, sig);
	tyg_ret(p, k32(p, 1));
	check(tyg_proc_end(p));
	p = begin("tg_opt_weak", GLOBAL, sig);
	tyg_ret(p, mul(p, tyg_call(p, sig, tyg_direct(tyg_symbol(m, "opt_weak", TYG_SYM_FUNC)), NULL, 0, NULL, NULL), k32(p, 10)));
	check(tyg_proc_end(p));
}

////////////////////////////////////////////////////////////////
// Counted loops
////////////////////////////////////////////////////////////////

// long long name(T start, T n) {
//   h = 0; for (i = start; i <cc> n; i++) h = h*31 + i; return h;
// }
// With `large` the body also has `if (h & 1) h += 5; else h ^= i;`, for fewer rounds at a time.
static void build_count(const char *name, tyg_scalar t, tyg_cond cc, int large) {
	const tyg_type *type = tyg_type_scalar(m, t);
	tyg_proc *p = begin(name, GLOBAL, sig_of(i64, type, type, NULL, NULL));
	tyg_local i = var(p, t == TYG_I32 ? 4 : 8, tyg_param(p, 0)), h = var(p, 8, k64(p, 0));
	tyg_loop(p);
	loop_while(p, cc, tyg_load(p, t, tyg_at_local(i, 0)), tyg_param(p, 1));
	tyg_val x = tyg_load(p, t, tyg_at_local(i, 0));
	if (t == TYG_I32) x = tyg_convert(p, TYG_SEXT, TYG_I64, x);
	tyg_store(p, tyg_at_local(h, 0), add(p, mul(p, at64(p, h, 0), k64(p, 31)), x));
	if (large) {
		tyg_if(p, tyg_cmp(p, TYG_NE, tyg_bin(p, TYG_AND, at64(p, h, 0), k64(p, 1)), k64(p, 0)));
		bump(p, TYG_I64, h, k64(p, 5));
		tyg_else(p);
		tyg_store(p, tyg_at_local(h, 0), tyg_bin(p, TYG_XOR, at64(p, h, 0), x));
		tyg_endif(p);
	}
	bump(p, t, i, tyg_iconst(p, t, 1));
	tyg_endloop(p);
	tyg_ret(p, at64(p, h, 0));
	check(tyg_proc_end(p));
}

static const tyg_type *record(int64_t size, int count, const tyg_type *a, const tyg_type *b, const tyg_type *c, const tyg_type *d) {
	tyg_field f[4];
	memset(f, 0, sizeof f);
	f[0].type = a; f[1].type = b; f[2].type = c; f[3].type = d;
	for (int i = 0; i < count; i++) f[i].offset = 8*i;
	return tyg_type_record(m, size, 8, f, count);
}

int main(int argc, char **argv) {
	tyg_target target;
	if (argc < 3 || !parse_target(argv[2], &target)) {
		fprintf(stderr, "usage: opt out.o linux-x64|linux-arm64|macos-arm64|macos-x64|windows [fast|o2|o3]\n");
		return 2;
	}
	for (int i = 3; i < argc; i++) {
		if (strcmp(argv[i], "fast") == 0) target.opt = TYG_OPT_FAST;
		if (strcmp(argv[i], "o2") == 0) target.opt = TYG_OPT_O2;
		if (strcmp(argv[i], "o3") == 0) target.opt = TYG_OPT_O3;
	}
	m = tyg_module_new(target, "opt.tg");
	if (!m) { fprintf(stderr, "no module\n"); return 1; }
	i32 = tyg_type_scalar(m, TYG_I32);
	i64 = tyg_type_scalar(m, TYG_I64);
	f64 = tyg_type_scalar(m, TYG_F64);
	ptr = tyg_type_ptr(m);
	pair = record(16, 2, i64, i64, NULL, NULL);
	dpair = record(16, 2, f64, f64, NULL, NULL);
	quad = record(32, 4, i64, i64, i64, i64);
	mixed = record(24, 3, i64, i32, f64, NULL);

	build_flag("tg_opt_ovf", 0);
	build_flag("tg_opt_cas", 1);
	build_irr();
	build_make_quad();
	build_immutable("tg_opt_immutable_32", 32);
	build_immutable("tg_opt_immutable_64", 64);
	build_as_variadic("tg_opt_as_variadic_pair", "takes_pair", 1);
	build_as_variadic("tg_opt_as_variadic", "takes_two", 0);
	build_calls_variadic();

	build_split();
	build_float_arg();
	build_reuse();
	build_implied("tg_opt_implied_s", TYG_SLT);
	build_implied("tg_opt_implied_u", TYG_ULT);
	build_divide("tg_opt_div_s8", TYG_I8, 8, 1);
	build_divide("tg_opt_div_u8", TYG_I8, 8, 0);
	build_divide("tg_opt_div_s16", TYG_I16, 16, 1);
	build_divide("tg_opt_div_u16", TYG_I16, 16, 0);
	build_divide("tg_opt_div_s32", TYG_I32, 32, 1);
	build_divide("tg_opt_div_u32", TYG_I32, 32, 0);
	build_divide("tg_opt_div_s64", TYG_I64, 64, 1);
	build_divide("tg_opt_div_u64", TYG_I64, 64, 0);
	build_invariant();
	build_invariant_div();
	build_tables();
	build_search("tg_opt_search_64", TYG_I64);
	build_search("tg_opt_search_32", TYG_I32);

	build_late();
	build_turn();
	build_swap();
	build_fib();
	build_weak();
	build_count("tg_opt_count_slt32", TYG_I32, TYG_SLT, 0);
	build_count("tg_opt_count_ult32", TYG_I32, TYG_ULT, 0);
	build_count("tg_opt_count_ne32", TYG_I32, TYG_NE, 0);
	build_count("tg_opt_count_slt64", TYG_I64, TYG_SLT, 0);
	build_count("tg_opt_count_ult64", TYG_I64, TYG_ULT, 0);
	build_count("tg_opt_count_ne64", TYG_I64, TYG_NE, 0);
	build_count("tg_opt_count_large", TYG_I32, TYG_SLT, 1);
	build_switch();
	check(tyg_module_write(m, argv[1]));
	tyg_module_free(m);
	return 0;
}
