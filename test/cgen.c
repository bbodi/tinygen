// Builds data, procedures and calls through the public API into one module, written as C
// source for the host or as an object for a native target. cgen_main.c checks the results,
// so the same main runs against both backends.
//
//   cc -std=c99 -Iinclude test/cgen.c src/tinygen.c -o cgen
//   ./cgen out.c [c|linux-x64|linux-arm64|macos-arm64|macos-x64|windows|c-<target>]
//   cc -std=c99 -Wall -Wextra out.c test/cgen_main.c -o cgen_main -lm && ./cgen_main
//
// "c", the default, writes C (TYG_OUTPUT_C) for the host target, c-<target> for another.
#include "tinygen.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static tyg_module *m;
static tyg_file file;
static tyg_target module_target;

static void check_at(int failed, int line) {
	if (failed) {
		fprintf(stderr, "cgen.c:%d: %s\n", line, tyg_error(m));
		exit(1);
	}
}
#define check(x) check_at((x), __LINE__)

static const tyg_type *ty(tyg_scalar s) { return tyg_type_scalar(m, s); }
static tyg_val k32(tyg_proc *p, long long v) { return tyg_iconst(p, TYG_I32, v); }
static tyg_val k64(tyg_proc *p, long long v) { return tyg_iconst(p, TYG_I64, v); }
static tyg_arg V(tyg_val v) { tyg_arg a; memset(&a, 0, sizeof(a)); a.val = v; return a; }
static tyg_arg M(tyg_addr at) { tyg_arg a; memset(&a, 0, sizeof(a)); a.mem = at; return a; }

// A signature of up to three parameters: the first NULL ends them.
static tyg_sig *sig(const tyg_type *ret, const tyg_type *p0, const tyg_type *p1, const tyg_type *p2, unsigned flags) {
	const tyg_type *ps[3] = {p0, p1, p2};
	int n = p0 ? p1 ? p2 ? 3 : 2 : 1 : 0;
	return tyg_sig_new(m, ret, ps, n, flags);
}

static tyg_proc *begin(const char *name, unsigned flags, tyg_sig *s) {
	return tyg_proc_begin(m, tyg_symbol(m, name, TYG_SYM_FUNC | flags), s);
}

static tyg_sym data(const char *name, unsigned flags, tyg_section section, const void *bytes, int64_t size, int64_t align) {
	tyg_sym s = tyg_symbol(m, name, flags);
	check(tyg_data(m, s, section, bytes, size, align));
	return s;
}

// Step 1: data. cd_blob holds &puts, bytes, &cd_greeting[3]; cd_ptrs points at what
// cgen_main.c cannot name: a static, a data symbol and a procedure whose names are not C
// identifiers; and at cd_ext, which this module leaves undefined and cgen_main.c defines.
static void build_data(void) {
	static const char greeting[] = "hello, tinygen";
	unsigned char blob[24], odd[3] = {1, 2, 3}, ptrs[32] = {0};
	int local = 42;
	long long weak = 7;
	for (int i = 0; i < 24; i++) blob[i] = (unsigned char)(0xa0 + i);
	tyg_sym str = data("cd_greeting", TYG_SYM_GLOBAL, TYG_SECTION_RODATA, greeting, sizeof(greeting), 1);
	// A full run of binary data, a pointer relocation, then a short final row.
	static unsigned char image[64000 + 8 + 4013];
	for (size_t i = 0; i < sizeof(image); i++) image[i] = (unsigned char)i;
	tyg_sym large = data("cd_large", TYG_SYM_GLOBAL, TYG_SECTION_RODATA, image, sizeof(image), 8);
	check(tyg_data_reloc(m, large, 64000, 8, str, 2));
	tyg_sym bl = data("cd_blob", TYG_SYM_GLOBAL, TYG_SECTION_DATA, blob, sizeof(blob), 8);
	check(tyg_data_reloc(m, bl, 0, 8, tyg_symbol(m, "puts", TYG_SYM_FUNC | TYG_SYM_FOREIGN | TYG_SYM_GLOBAL), 0));
	check(tyg_data_reloc(m, bl, 16, 8, str, 3));
	data("cd_zeros", TYG_SYM_GLOBAL, TYG_SECTION_BSS, NULL, 64, 16);
	data("cd_tls", TYG_SYM_GLOBAL, TYG_SECTION_TBSS, NULL, 32, 8);
	// static thread locals: C has no declaration of one apart from its definition
	data("cd_tls_own", 0, TYG_SECTION_TBSS, NULL, 16, 8);
	data("cd_tls_own_init", 0, TYG_SECTION_TDATA, &local, sizeof(local), 4);
	data("cd_weak", TYG_SYM_GLOBAL | TYG_SYM_WEAK, TYG_SECTION_DATA, &weak, sizeof(weak), 8);
	tyg_sym pt = data("cd_ptrs", TYG_SYM_GLOBAL, TYG_SECTION_RODATA, ptrs, sizeof(ptrs), 16); // 16: the x86-64 ABI aligns an array of 16 bytes or more to 16, which UBSan checks in the main
	check(tyg_data_reloc(m, pt, 0, 8, data("cd_local", 0, TYG_SECTION_DATA, &local, sizeof(local), 4), 0));
	check(tyg_data_reloc(m, pt, 8, 8, data("cd.odd$name", TYG_SYM_GLOBAL, TYG_SECTION_DATA, odd, sizeof(odd), 1), 1));
	check(tyg_data_reloc(m, pt, 16, 8, tyg_symbol(m, "tg.dot$name", TYG_SYM_FUNC | TYG_SYM_GLOBAL), 0));
	check(tyg_data_reloc(m, pt, 24, 8, tyg_symbol(m, "cd_ext", TYG_SYM_GLOBAL), 0));
}

// Step 2: procedure bodies.

// T name(T a, T b) { return a op b; }
static void build_bin(const char *name, tyg_scalar s, tyg_binop op) {
	tyg_proc *p = begin(name, TYG_SYM_GLOBAL, sig(ty(s), ty(s), ty(s), NULL, 0));
	tyg_ret(p, tyg_bin(p, op, tyg_param(p, 0), tyg_param(p, 1)));
	check(tyg_proc_end(p));
}

static void build_un(const char *name, tyg_scalar s, tyg_unop op) {
	tyg_proc *p = begin(name, TYG_SYM_GLOBAL, sig(ty(s), ty(s), NULL, NULL, TYG_SIG_CONST));
	tyg_ret(p, tyg_un(p, op, tyg_param(p, 0)));
	check(tyg_proc_end(p));
}

// int8_t name(T a, T b) { return a cond b; }
static void build_cmp(const char *name, tyg_scalar s, tyg_cond c) {
	tyg_proc *p = begin(name, TYG_SYM_GLOBAL, sig(ty(TYG_I8), ty(s), ty(s), NULL, 0));
	tyg_ret(p, tyg_cmp(p, c, tyg_param(p, 0), tyg_param(p, 1)));
	check(tyg_proc_end(p));
}

static void build_conv(const char *name, tyg_conv op, tyg_scalar from, tyg_scalar to) {
	tyg_proc *p = begin(name, TYG_SYM_GLOBAL, sig(ty(to), ty(from), NULL, NULL, 0));
	tyg_ret(p, tyg_convert(p, op, to, tyg_param(p, 0)));
	check(tyg_proc_end(p));
}

static const char *const bin_names[] = {"add", "sub", "mul", "sdiv", "udiv", "srem", "urem", "and", "or", "xor", "shl", "lshr", "ashr"};
static const tyg_binop bin_ops[] = {TYG_ADD, TYG_SUB, TYG_MUL, TYG_SDIV, TYG_UDIV, TYG_SREM, TYG_UREM, TYG_AND, TYG_OR, TYG_XOR, TYG_SHL, TYG_LSHR, TYG_ASHR};
static const char *const cond_names[] = {"eq", "ne", "slt", "sle", "sgt", "sge", "ult", "ule", "ugt", "uge", "feq", "fne", "flt", "fle", "fgt", "fge"};

static void build_ops(void) {
	char name[64];
	for (int i = 0; i < 13; i++) {
		snprintf(name, sizeof(name), "tg_b8_%s", bin_names[i]);
		build_bin(name, TYG_I8, bin_ops[i]);
		snprintf(name, sizeof(name), "tg_b64_%s", bin_names[i]);
		build_bin(name, TYG_I64, bin_ops[i]);
	}
	build_bin("tg_f_add", TYG_F64, TYG_FADD);
	build_bin("tg_f_sub", TYG_F64, TYG_FSUB);
	build_bin("tg_f_mul", TYG_F32, TYG_FMUL);
	build_bin("tg_f_div", TYG_F32, TYG_FDIV);
	build_un("tg_u8_neg", TYG_I8, TYG_NEG);
	build_un("tg_u8_not", TYG_I8, TYG_NOT);
	build_un("tg_u64_neg", TYG_I64, TYG_NEG);
	build_un("tg_u64_not", TYG_I64, TYG_NOT);
	build_un("tg_uf_neg", TYG_F64, TYG_FNEG);
	for (int c = 0; c < 10; c++) {
		snprintf(name, sizeof(name), "tg_c8_%s", cond_names[c]);
		build_cmp(name, TYG_I8, (tyg_cond)(TYG_EQ + c));
		snprintf(name, sizeof(name), "tg_c32_%s", cond_names[c]);
		build_cmp(name, TYG_I32, (tyg_cond)(TYG_EQ + c));
	}
	for (int c = 10; c < 16; c++) {
		snprintf(name, sizeof(name), "tg_cf_%s", cond_names[c]);
		build_cmp(name, TYG_F64, (tyg_cond)(TYG_EQ + c));
	}
	build_conv("tg_sext_8_64", TYG_SEXT, TYG_I8, TYG_I64);
	build_conv("tg_zext_16_32", TYG_ZEXT, TYG_I16, TYG_I32);
	build_conv("tg_trunc_64_8", TYG_TRUNC, TYG_I64, TYG_I8);
	build_conv("tg_sitof_8_32", TYG_SITOF, TYG_I8, TYG_F32);
	build_conv("tg_uitof_64_64", TYG_UITOF, TYG_I64, TYG_F64);
	build_conv("tg_uitof_32_32", TYG_UITOF, TYG_I32, TYG_F32);
	build_conv("tg_ftosi_32_8", TYG_FTOSI, TYG_F32, TYG_I8);
	build_conv("tg_ftosi_64_64", TYG_FTOSI, TYG_F64, TYG_I64);
	build_conv("tg_ftoui_64_64", TYG_FTOUI, TYG_F64, TYG_I64);
	build_conv("tg_ftoui_64_32", TYG_FTOUI, TYG_F64, TYG_I32);
	build_conv("tg_fext", TYG_FEXT, TYG_F32, TYG_F64);
	build_conv("tg_ftrunc", TYG_FTRUNC, TYG_F64, TYG_F32);
	build_conv("tg_bitcast_f64_i64", TYG_BITCAST, TYG_F64, TYG_I64);
	build_conv("tg_bitcast_i32_f32", TYG_BITCAST, TYG_I32, TYG_F32);
}

// int64_t tg_select(int32_t c, int64_t a, int64_t b) { return c ? a : b; }
// double tg_fconsts(int32_t i): i == 0: 3.14159, 1: -0.0, 2: inf (f32), else nan
static void build_select(void) {
	tyg_proc *p = begin("tg_select", TYG_SYM_GLOBAL, sig(ty(TYG_I64), ty(TYG_I32), ty(TYG_I64), ty(TYG_I64), 0));
	tyg_ret(p, tyg_select(p, tyg_param(p, 0), tyg_param(p, 1), tyg_param(p, 2)));
	check(tyg_proc_end(p));
	p = begin("tg_fconsts", TYG_SYM_GLOBAL, sig(ty(TYG_F64), ty(TYG_I32), NULL, NULL, 0));
	tyg_val i = tyg_param(p, 0);
	double inf = 1e308 * 10;
	tyg_val r = tyg_fconst(p, TYG_F64, inf - inf);
	r = tyg_select(p, tyg_cmp(p, TYG_EQ, i, k32(p, 2)), tyg_convert(p, TYG_FEXT, TYG_F64, tyg_fconst(p, TYG_F32, inf)), r);
	r = tyg_select(p, tyg_cmp(p, TYG_EQ, i, k32(p, 1)), tyg_fconst(p, TYG_F64, -0.0), r);
	r = tyg_select(p, tyg_cmp(p, TYG_EQ, i, k32(p, 0)), tyg_fconst(p, TYG_F64, 3.14159), r);
	tyg_ret(p, r);
	check(tyg_proc_end(p));
	// int64_t tg_switch(int64_t x): 10 for 0, 50 for 5, -30 for -3, 99 for INT64_MIN, -1 else
	p = begin("tg_switch", TYG_SYM_GLOBAL, sig(ty(TYG_I64), ty(TYG_I64), NULL, NULL, 0));
	{
		int64_t vals[4] = { 0, 5, -3, INT64_MIN };
		int64_t res[4] = { 10, 50, -30, 99 };
		tyg_block t[4], def = tyg_block_new(p);
		for (int k = 0; k < 4; k++) t[k] = tyg_block_new(p);
		tyg_branch_table(p, tyg_param(p, 0), 4, vals, t, def);
		for (int k = 0; k < 4; k++) {
			tyg_block_set(p, t[k]);
			tyg_ret(p, k64(p, res[k]));
		}
		tyg_block_set(p, def);
		tyg_ret(p, k64(p, -1));
	}
	check(tyg_proc_end(p));
	// int64_t tg_typed_locals(int64_t x, int64_t *q): typed locals of each kind (tyg_local_typed):
	// i64 a = x; i64 *pq = q; *pq = a + 1; double f = a; int32_t n = x; then a written through its
	// own address to 7; returns a * 1000 + (int64_t)f + n, the C output assigns them plainly
	p = begin("tg_typed_locals", TYG_SYM_GLOBAL, sig(ty(TYG_I64), ty(TYG_I64), tyg_type_ptr(m), NULL, 0));
	{
		tyg_local la = tyg_local_typed(p, ty(TYG_I64), 0), lq = tyg_local_typed(p, tyg_type_ptr(m), 0);
		tyg_local lf = tyg_local_typed(p, ty(TYG_F64), 0), ln = tyg_local_typed(p, ty(TYG_I32), 0);
		tyg_val x = tyg_param(p, 0);
		tyg_store(p, tyg_at_local(la, 0), x);
		tyg_store(p, tyg_at_local(lq, 0), tyg_param(p, 1));
		tyg_val a = tyg_load(p, TYG_I64, tyg_at_local(la, 0));
		tyg_val pq = tyg_load(p, TYG_PTR, tyg_at_local(lq, 0));
		tyg_store(p, tyg_at_val(pq, 0), tyg_bin(p, TYG_ADD, a, k64(p, 1)));
		// each local read twice, so none folds into its one read (tg_c_fold_locals)
		tyg_val pq2 = tyg_load(p, TYG_PTR, tyg_at_local(lq, 0));
		tyg_store(p, tyg_at_val(pq2, 0), tyg_bin(p, TYG_ADD, a, k64(p, 1)));
		tyg_store(p, tyg_at_local(lf, 0), tyg_convert(p, TYG_SITOF, TYG_F64, a));
		tyg_store(p, tyg_at_local(ln, 0), tyg_convert(p, TYG_TRUNC, TYG_I32, x));
		tyg_val pa = tyg_addr_of(p, tyg_at_local(la, 0));
		tyg_store(p, tyg_at_val(pa, 0), k64(p, 7));
		tyg_val a7 = tyg_load(p, TYG_I64, tyg_at_local(la, 0));
		tyg_val f = tyg_convert(p, TYG_FTOSI, TYG_I64, tyg_load(p, TYG_F64, tyg_at_local(lf, 0)));
		tyg_val n = tyg_convert(p, TYG_SEXT, TYG_I64, tyg_load(p, TYG_I32, tyg_at_local(ln, 0)));
		tyg_val f2 = tyg_convert(p, TYG_FTOSI, TYG_I64, tyg_load(p, TYG_F64, tyg_at_local(lf, 0)));
		tyg_val n2 = tyg_convert(p, TYG_SEXT, TYG_I64, tyg_load(p, TYG_I32, tyg_at_local(ln, 0)));
		tyg_val sum = tyg_bin(p, TYG_ADD, tyg_bin(p, TYG_ADD, tyg_bin(p, TYG_MUL, a7, k64(p, 1000)), f), n);
		tyg_ret(p, tyg_bin(p, TYG_ADD, sum, tyg_bin(p, TYG_SUB, tyg_bin(p, TYG_SUB, f2, f), tyg_bin(p, TYG_SUB, n2, n))));
	}
	check(tyg_proc_end(p));
	// int64_t tg_chain(int64_t x): a typed local a = x * 5, b = a, return b + 1: one expression,
	// no local left (tg_c_fold_locals)
	p = begin("tg_chain", TYG_SYM_GLOBAL, sig(ty(TYG_I64), ty(TYG_I64), NULL, NULL, 0));
	{
		tyg_local la = tyg_local_typed(p, ty(TYG_I64), 0), lb = tyg_local_typed(p, ty(TYG_I64), 0);
		tyg_store(p, tyg_at_local(la, 0), tyg_bin(p, TYG_MUL, tyg_param(p, 0), k64(p, 5)));
		tyg_store(p, tyg_at_local(lb, 0), tyg_load(p, TYG_I64, tyg_at_local(la, 0)));
		tyg_ret(p, tyg_bin(p, TYG_ADD, tyg_load(p, TYG_I64, tyg_at_local(lb, 0)), k64(p, 1)));
	}
	check(tyg_proc_end(p));
	// int64_t tg_struct(int64_t n): structured control flow (tyg_if, tyg_loop):
	//   s = 0; i = 0; for (;;) { if (i >= n) break; if (i % 3 == 0) s += i; else { if (i == 7)
	//   { i += 1; continue; } s -= 1; } if (1) s += 100; for (;;) { if (s > 1000000) break 2 (out of
	//   both); break; } i += 1; } return s;
	p = begin("tg_struct", TYG_SYM_GLOBAL, sig(ty(TYG_I64), ty(TYG_I64), NULL, NULL, 0));
	{
		tyg_local ls = tyg_local_typed(p, ty(TYG_I64), 0), li = tyg_local_typed(p, ty(TYG_I64), 0);
		tyg_val n = tyg_param(p, 0);
		tyg_store(p, tyg_at_local(ls, 0), k64(p, 0));
		tyg_store(p, tyg_at_local(li, 0), k64(p, 0));
		tyg_loop(p);
		tyg_val i = tyg_load(p, TYG_I64, tyg_at_local(li, 0));
		tyg_if_not(p, tyg_cmp(p, TYG_SLT, i, n));
		tyg_break(p, 0);
		tyg_endif(p);
		i = tyg_load(p, TYG_I64, tyg_at_local(li, 0));
		tyg_if(p, tyg_cmp(p, TYG_EQ, tyg_bin(p, TYG_SREM, i, k64(p, 3)), k64(p, 0)));
		tyg_store(p, tyg_at_local(ls, 0), tyg_bin(p, TYG_ADD, tyg_load(p, TYG_I64, tyg_at_local(ls, 0)), i));
		tyg_else(p);
		tyg_if(p, tyg_cmp(p, TYG_EQ, i, k64(p, 7)));
		tyg_store(p, tyg_at_local(li, 0), tyg_bin(p, TYG_ADD, i, k64(p, 1)));
		tyg_continue(p, 0);
		tyg_endif(p);
		tyg_store(p, tyg_at_local(ls, 0), tyg_bin(p, TYG_SUB, tyg_load(p, TYG_I64, tyg_at_local(ls, 0)), k64(p, 1)));
		tyg_endif(p);
		tyg_if(p, k32(p, 1));
		tyg_store(p, tyg_at_local(ls, 0), tyg_bin(p, TYG_ADD, tyg_load(p, TYG_I64, tyg_at_local(ls, 0)), k64(p, 100)));
		tyg_endif(p);
		tyg_loop(p);
		tyg_if(p, tyg_cmp(p, TYG_SGT, tyg_load(p, TYG_I64, tyg_at_local(ls, 0)), k64(p, 1000000)));
		tyg_break(p, 1);
		tyg_endif(p);
		tyg_break(p, 0);
		tyg_endloop(p);
		tyg_store(p, tyg_at_local(li, 0), tyg_bin(p, TYG_ADD, tyg_load(p, TYG_I64, tyg_at_local(li, 0)), k64(p, 1)));
		tyg_endloop(p);
		tyg_ret(p, tyg_load(p, TYG_I64, tyg_at_local(ls, 0)));
	}
	check(tyg_proc_end(p));
	// int64_t tg_switch_body(int64_t x): a switch with its bodies (tyg_switch):
	//   s = 0; i = 0; for (;;) { if (!(i < x)) break; v = i % 5; i += 1; switch (v) { case 0: case 2:
	//   s += 1; break; case 1: s += 10; if (s > 100) <break out of the loop>; break; case 3: continue;
	//   default: s += 1000; } s += 5; } return s;
	p = begin("tg_switch_body", TYG_SYM_GLOBAL, sig(ty(TYG_I64), ty(TYG_I64), NULL, NULL, 0));
	{
		tyg_local ls = tyg_local_typed(p, ty(TYG_I64), 0), li = tyg_local_typed(p, ty(TYG_I64), 0);
		tyg_val x = tyg_param(p, 0);
		tyg_store(p, tyg_at_local(ls, 0), k64(p, 0));
		tyg_store(p, tyg_at_local(li, 0), k64(p, 0));
		tyg_loop(p);
		tyg_val i = tyg_load(p, TYG_I64, tyg_at_local(li, 0));
		tyg_if_not(p, tyg_cmp(p, TYG_SLT, i, x));
		tyg_break(p, 0);
		tyg_endif(p);
		tyg_val v = tyg_bin(p, TYG_SREM, i, k64(p, 5));
		tyg_store(p, tyg_at_local(li, 0), tyg_bin(p, TYG_ADD, i, k64(p, 1)));
		int64_t vals[4] = { 0, 2, 1, 3 };
		int cases[4] = { 0, 0, 1, 2 };
		tyg_switch(p, v, 4, vals, cases, 3);
		tyg_case(p, 0);
		tyg_store(p, tyg_at_local(ls, 0), tyg_bin(p, TYG_ADD, tyg_load(p, TYG_I64, tyg_at_local(ls, 0)), k64(p, 1)));
		tyg_case(p, 1);
		tyg_store(p, tyg_at_local(ls, 0), tyg_bin(p, TYG_ADD, tyg_load(p, TYG_I64, tyg_at_local(ls, 0)), k64(p, 10)));
		tyg_if(p, tyg_cmp(p, TYG_SGT, tyg_load(p, TYG_I64, tyg_at_local(ls, 0)), k64(p, 100)));
		tyg_break(p, 0);
		tyg_endif(p);
		tyg_case(p, 2);
		tyg_continue(p, 0);
		tyg_default(p);
		tyg_store(p, tyg_at_local(ls, 0), tyg_bin(p, TYG_ADD, tyg_load(p, TYG_I64, tyg_at_local(ls, 0)), k64(p, 1000)));
		tyg_endswitch(p);
		tyg_store(p, tyg_at_local(ls, 0), tyg_bin(p, TYG_ADD, tyg_load(p, TYG_I64, tyg_at_local(ls, 0)), k64(p, 5)));
		tyg_endloop(p);
		tyg_ret(p, tyg_load(p, TYG_I64, tyg_at_local(ls, 0)));
	}
	check(tyg_proc_end(p));
	// int64_t tg_two_switches(int64_t x): a switch with bodies, then a tyg_branch_table in the same
	// procedure: y = x == 1 ? 10 : x == 2 ? 20 : 0; then 100 + y for x == 3, 200 + y for x == 1,
	// y else
	p = begin("tg_two_switches", TYG_SYM_GLOBAL, sig(ty(TYG_I64), ty(TYG_I64), NULL, NULL, 0));
	{
		tyg_local ly = tyg_local_typed(p, ty(TYG_I64), 0);
		tyg_val x = tyg_param(p, 0);
		tyg_store(p, tyg_at_local(ly, 0), k64(p, 0));
		int64_t v1[2] = { 1, 2 };
		int c1[2] = { 0, 1 };
		tyg_switch(p, x, 2, v1, c1, 2);
		tyg_case(p, 0);
		tyg_store(p, tyg_at_local(ly, 0), k64(p, 10));
		tyg_case(p, 1);
		tyg_store(p, tyg_at_local(ly, 0), k64(p, 20));
		tyg_endswitch(p);
		int64_t v2[2] = { 3, 1 };
		tyg_block t[2] = { tyg_block_new(p), tyg_block_new(p) }, def = tyg_block_new(p);
		tyg_branch_table(p, x, 2, v2, t, def);
		tyg_val y;
		tyg_block_set(p, t[0]);
		y = tyg_load(p, TYG_I64, tyg_at_local(ly, 0));
		tyg_ret(p, tyg_bin(p, TYG_ADD, y, k64(p, 100)));
		tyg_block_set(p, t[1]);
		y = tyg_load(p, TYG_I64, tyg_at_local(ly, 0));
		tyg_ret(p, tyg_bin(p, TYG_ADD, y, k64(p, 200)));
		tyg_block_set(p, def);
		tyg_ret(p, tyg_load(p, TYG_I64, tyg_at_local(ly, 0)));
	}
	check(tyg_proc_end(p));
	// int64_t tg_named(struct Point *q): records named for the C (tyg_type_name), struct Point
	// { int64_t x; int32_t y; } and a second record asking for the name, Point_2 { int32_t z; }:
	// q->y += 1; returns q->x * 10 + q->y, through a Point_2 local holding y
	{
		tyg_field pf[2] = { { ty(TYG_I64), 0 }, { ty(TYG_I32), 8 } };
		const tyg_type *pt = tyg_type_record(m, 16, 8, pf, 2);
		const char *pn[2] = { "x", "y" };
		check(tyg_type_name(m, pt, "Point", pn));
		tyg_field zf[1] = { { ty(TYG_I32), 0 } };
		const tyg_type *zt = tyg_type_record(m, 4, 4, zf, 1);
		const char *zn[1] = { "z" };
		check(tyg_type_name(m, zt, "Point", zn));
		p = begin("tg_named", TYG_SYM_GLOBAL, sig(ty(TYG_I64), tyg_type_ptr(m), NULL, NULL, 0));
		tyg_val q = tyg_param(p, 0);
		tyg_addr ay = tyg_at_field(tyg_at_val(q, 0), pt, 1);
		tyg_store(p, ay, tyg_bin(p, TYG_ADD, tyg_load(p, TYG_I32, ay), k32(p, 1)));
		tyg_local lz = tyg_local_typed(p, zt, 8);   // named pz: pz.z in the C
		tyg_debug_var(p, "pz", tyg_type_base(m, "int", 4, TYG_DT_SIGNED), tyg_at_local(lz, 0), file, 80);
		tyg_addr az = tyg_at_field(tyg_at_local(lz, 0), zt, 0);
		tyg_store(p, az, tyg_load(p, TYG_I32, ay));
		tyg_val x = tyg_load(p, TYG_I64, tyg_at_field(tyg_at_val(q, 0), pt, 0));
		tyg_val y = tyg_convert(p, TYG_SEXT, TYG_I64, tyg_load(p, TYG_I32, az));
		tyg_ret(p, tyg_bin(p, TYG_ADD, tyg_bin(p, TYG_MUL, x, k64(p, 10)), y));
		check(tyg_proc_end(p));
	}
	// int64_t tg_entry_last(int64_t x): the entry jumps to a block filled last, which sets a local
	// to 40 and jumps back to the body: x + 40, printed in order with no goto
	p = begin("tg_entry_last", TYG_SYM_GLOBAL, sig(ty(TYG_I64), ty(TYG_I64), NULL, NULL, 0));
	{
		tyg_block late = tyg_block_new(p), body = tyg_block_new(p);
		tyg_local l = tyg_local_typed(p, ty(TYG_I64), 0);
		tyg_val x = tyg_param(p, 0);
		tyg_jump(p, late);
		tyg_block_set(p, body);
		tyg_ret(p, tyg_bin(p, TYG_ADD, x, tyg_load(p, TYG_I64, tyg_at_local(l, 0))));
		tyg_block_set(p, late);
		tyg_store(p, tyg_at_local(l, 0), k64(p, 40));
		tyg_jump(p, body);
	}
	check(tyg_proc_end(p));
	// int64_t tg_forward(int64_t x): a variable acc = x * 3, then acc = acc ^ (acc << 13), with
	// the values the builder holds read as acc in the C (tg_c_forward_vars): acc + x * 3
	p = begin("tg_forward", TYG_SYM_GLOBAL, sig(ty(TYG_I64), ty(TYG_I64), NULL, NULL, 0));
	{
		tyg_local acc = tyg_local_new(p, 8, 8);
		tyg_debug_var(p, "acc", tyg_type_base(m, "long long", 8, TYG_DT_SIGNED), tyg_at_local(acc, 0), file, 70);
		tyg_val a = tyg_bin(p, TYG_MUL, tyg_param(p, 0), k64(p, 3));
		tyg_store(p, tyg_at_local(acc, 0), a);
		tyg_val b = tyg_bin(p, TYG_XOR, a, tyg_bin(p, TYG_SHL, a, k64(p, 13)));
		tyg_store(p, tyg_at_local(acc, 0), b);
		tyg_ret(p, tyg_bin(p, TYG_ADD, b, a));
	}
	check(tyg_proc_end(p));
	// int64_t tg_switch_known(void): a switch on the constant 5, whose first test folds to a jump
	// into the chain: 50
	p = begin("tg_switch_known", TYG_SYM_GLOBAL, sig(ty(TYG_I64), NULL, NULL, NULL, 0));
	{
		int64_t vals[3] = { 0, 5, 9 };
		tyg_block t[3], def = tyg_block_new(p);
		for (int k = 0; k < 3; k++) t[k] = tyg_block_new(p);
		tyg_branch_table(p, k64(p, 5), 3, vals, t, def);
		for (int k = 0; k < 3; k++) {
			tyg_block_set(p, t[k]);
			tyg_ret(p, k64(p, 10 * vals[k]));
		}
		tyg_block_set(p, def);
		tyg_ret(p, k64(p, -1));
	}
	check(tyg_proc_end(p));
	// int32_t tg_switch8(int8_t x): x * 2 for 1 and 2 (one target), 7 for -1, x else
	p = begin("tg_switch8", TYG_SYM_GLOBAL, sig(ty(TYG_I32), ty(TYG_I8), NULL, NULL, 0));
	{
		int64_t vals[3] = { 1, 2, -1 };
		tyg_block two = tyg_block_new(p), seven = tyg_block_new(p), def = tyg_block_new(p);
		tyg_block t[3] = { two, two, seven };
		tyg_val x = tyg_param(p, 0);
		tyg_branch_table(p, x, 3, vals, t, def);
		tyg_block_set(p, two);
		tyg_ret(p, tyg_bin(p, TYG_MUL, tyg_convert(p, TYG_SEXT, TYG_I32, x), k32(p, 2)));
		tyg_block_set(p, seven);
		tyg_ret(p, k32(p, 7));
		tyg_block_set(p, def);
		tyg_ret(p, tyg_convert(p, TYG_SEXT, TYG_I32, x));
	}
	check(tyg_proc_end(p));
}

// int32_t tg_counter;
// int32_t tg_volatile(int32_t *q, int32_t v) { *(volatile)&q[1] = v + 1; tg_counter += *(volatile)&q[1]; return tg_counter; }
// int64_t tg_mem(const int64_t *src): copy src[0..4) to a local l, zero l[1], move l[1..3) to
// l[2..4), return l[1] + l[0] + l[1] + l[2] + l[3]; with a debug variable and #line
// void tg_fill(char *dst, const char *src, int32_t byte, int64_t n) { memcpy(dst, src, n); memset(dst + n, byte, n); }
static void build_memory(void) {
	const tyg_type *ptr = tyg_type_ptr(m), *i32 = ty(TYG_I32), *i64 = ty(TYG_I64);
	int zero = 0;
	tyg_sym counter = data("tg_counter", TYG_SYM_GLOBAL, TYG_SECTION_DATA, &zero, 4, 4);
	tyg_proc *p = begin("tg_volatile", TYG_SYM_GLOBAL, sig(i32, ptr, i32, NULL, 0));
	tyg_addr q1 = tyg_at_val(tyg_param(p, 0), 4);
	tyg_store_volatile(p, q1, tyg_bin(p, TYG_ADD, tyg_param(p, 1), k32(p, 1)));
	tyg_val x = tyg_load_volatile(p, TYG_I32, q1);
	tyg_val c = tyg_load_volatile(p, TYG_I32, tyg_at_sym(counter, 0));
	tyg_store_volatile(p, tyg_at_sym(counter, 0), tyg_bin(p, TYG_ADD, c, x));
	tyg_ret(p, tyg_load(p, TYG_I32, tyg_at_sym(counter, 0)));
	check(tyg_proc_end(p));

	p = begin("tg_mem", TYG_SYM_GLOBAL, sig(i64, ptr, NULL, NULL, 0));
	tyg_local l = tyg_local_new(p, 32, 32);
	tyg_debug_var(p, "l", tyg_type_base(m, "long long", 8, TYG_DT_SIGNED), tyg_at_local(l, 0), file, 30);
	tyg_loc(p, file, 31, 1);
	tyg_copy(p, tyg_at_local(l, 0), tyg_at_val(tyg_param(p, 0), 0), 32);
	tyg_zero(p, tyg_at_local(l, 8), 8);
	tyg_val s = tyg_load(p, TYG_I64, tyg_at_local(l, 8));
	tyg_move(p, tyg_at_local(l, 16), tyg_at_local(l, 8), 16);
	for (int i = 0; i < 4; i++) s = tyg_bin(p, TYG_ADD, s, tyg_load(p, TYG_I64, tyg_at_local(l, 8 * i)));
	tyg_ret(p, s);
	check(tyg_proc_end(p));

	// no tyg_ret: the builder returns at the end
	const tyg_type *params[4] = {ptr, ptr, i32, i64};
	p = tyg_proc_begin(m, tyg_symbol(m, "tg_fill", TYG_SYM_FUNC | TYG_SYM_GLOBAL), tyg_sig_new(m, NULL, params, 4, 0));
	tyg_val dst = tyg_param(p, 0), n = tyg_param(p, 3);
	tyg_copy_dyn(p, dst, tyg_param(p, 1), n);
	tyg_set_dyn(p, tyg_ptr_add(p, dst, n), tyg_param(p, 2), n);
	check(tyg_proc_end(p));
}

// int32_t tg_trap_if(int32_t x) { if (x == 12345) trap; return x * 2; }
// void tg_store_void(int64_t *q, int64_t v) { *q = v; return; }
// char *tg_ptr_add(char *q, int64_t n) { return q + n; }
// struct R { int32_t a; int64_t b; }; int64_t tg_rec_sum(struct R r, int32_t k) { return r.a + r.b * k; }
static void build_misc(void) {
	const tyg_type *ptr = tyg_type_ptr(m), *i32 = ty(TYG_I32), *i64 = ty(TYG_I64);
	tyg_proc *p = begin("tg_trap_if", TYG_SYM_GLOBAL, sig(i32, i32, NULL, NULL, 0));
	tyg_loc(p, file, 40, 1);
	tyg_block bad = tyg_block_new(p), ok = tyg_block_new(p);
	tyg_branch(p, tyg_cmp(p, TYG_EQ, tyg_param(p, 0), k32(p, 12345)), bad, ok);
	tyg_block_set(p, bad);
	tyg_trap(p);
	tyg_block_set(p, ok);
	tyg_ret(p, tyg_bin(p, TYG_MUL, tyg_param(p, 0), k32(p, 2)));
	check(tyg_proc_end(p));

	p = begin("tg_store_void", TYG_SYM_GLOBAL, sig(ty(TYG_VOID), ptr, i64, NULL, 0));
	tyg_store(p, tyg_at_val(tyg_param(p, 0), 0), tyg_param(p, 1));
	tyg_ret_void(p);
	check(tyg_proc_end(p));

	p = begin("tg_ptr_add", TYG_SYM_GLOBAL, sig(ptr, ptr, i64, NULL, 0));
	tyg_ret(p, tyg_bin(p, TYG_ADD, tyg_param(p, 0), tyg_param(p, 1)));
	check(tyg_proc_end(p));

	tyg_field fields[2] = {{NULL, 0}, {NULL, 8}};
	fields[0].type = i32;
	fields[1].type = i64;
	p = begin("tg_rec_sum", TYG_SYM_GLOBAL, sig(i64, tyg_type_record(m, 16, 8, fields, 2), i32, NULL, 0));
	tyg_val rp = tyg_param(p, 0);
	tyg_val a = tyg_convert(p, TYG_SEXT, TYG_I64, tyg_load(p, TYG_I32, tyg_at_val(rp, 0)));
	tyg_val b = tyg_load(p, TYG_I64, tyg_at_val(rp, 8));
	tyg_val k = tyg_convert(p, TYG_SEXT, TYG_I64, tyg_param(p, 1));
	tyg_ret(p, tyg_bin(p, TYG_ADD, a, tyg_bin(p, TYG_MUL, b, k)));
	check(tyg_proc_end(p));

	// a static procedure nothing calls, a debug trap, and a name that is not a C identifier
	p = begin("tg_static_helper", 0, sig(i32, NULL, NULL, NULL, 0));
	tyg_ret(p, k32(p, 1));
	check(tyg_proc_end(p));
	p = begin("tg_debug_trap_never_called", TYG_SYM_GLOBAL, sig(NULL, NULL, NULL, NULL, 0));
	tyg_debug_trap(p);
	tyg_unreachable(p);
	check(tyg_proc_end(p));
	p = begin("tg.dot$name", TYG_SYM_GLOBAL, sig(i32, NULL, NULL, NULL, 0));
	tyg_ret(p, k32(p, -5));
	check(tyg_proc_end(p));
}

// Step 3: calls.

// static int cc_twice(int x) { return 2 * x; }   int cc_call_static(int x) { return cc_twice(x) + 1; }
// int (*cc_fptr)(int) = cc_twice;                int cc_call_ind(int x) { return cc_fptr(x) + 3; }
// long long cc_two_sigs(long long a): cc_ext(a, 5) + cc_ext((void *)a, 7), two signatures for
// one symbol, then memcpy (a libc name, mangled) of the sum to a local and back
static void build_calls(void) {
	const tyg_type *i32 = ty(TYG_I32), *i64 = ty(TYG_I64), *ptr = tyg_type_ptr(m);
	static const unsigned char zero8[8];
	tyg_sig *s_ii = sig(i32, i32, NULL, NULL, 0);
	tyg_sym twice = tyg_symbol(m, "cc_twice", TYG_SYM_FUNC);
	tyg_proc *p = tyg_proc_begin(m, twice, s_ii);
	tyg_ret(p, tyg_bin(p, TYG_MUL, tyg_param(p, 0), k32(p, 2)));
	check(tyg_proc_end(p));
	p = begin("cc_call_static", TYG_SYM_GLOBAL, s_ii);
	tyg_arg a = V(tyg_param(p, 0));
	tyg_ret(p, tyg_bin(p, TYG_ADD, tyg_call(p, s_ii, tyg_direct(twice), &a, 1, NULL, NULL), k32(p, 1)));
	check(tyg_proc_end(p));

	tyg_sym fptr = data("cc_fptr", TYG_SYM_GLOBAL, TYG_SECTION_DATA, zero8, 8, 8);
	check(tyg_data_reloc(m, fptr, 0, 8, twice, 0));
	p = begin("cc_call_ind", TYG_SYM_GLOBAL, s_ii);
	a = V(tyg_param(p, 0));
	tyg_val f = tyg_load(p, TYG_PTR, tyg_at_sym(fptr, 0));
	tyg_ret(p, tyg_bin(p, TYG_ADD, tyg_call(p, s_ii, tyg_indirect(f), &a, 1, NULL, NULL), k32(p, 3)));
	check(tyg_proc_end(p));

	// int cc_bumped; static int cc_bump(int x) { return cc_bumped += x; }  int (*cc_fbump)(int) = cc_bump;
	// int cc_call_ind_drop(int x) { cc_fbump(3); return cc_bumped + x; }: a call through a pointer
	// whose result goes unread stays, for what it does
	tyg_sym bumped = data("cc_bumped", TYG_SYM_GLOBAL, TYG_SECTION_DATA, zero8, 4, 4);
	tyg_sym bump = tyg_symbol(m, "cc_bump", TYG_SYM_FUNC);
	p = tyg_proc_begin(m, bump, s_ii);
	tyg_val sum = tyg_bin(p, TYG_ADD, tyg_load(p, TYG_I32, tyg_at_sym(bumped, 0)), tyg_param(p, 0));
	tyg_store(p, tyg_at_sym(bumped, 0), sum);
	tyg_ret(p, sum);
	check(tyg_proc_end(p));
	tyg_sym fbump = data("cc_fbump", 0, TYG_SECTION_DATA, zero8, 8, 8);
	check(tyg_data_reloc(m, fbump, 0, 8, bump, 0));
	p = begin("cc_call_ind_drop", TYG_SYM_GLOBAL, s_ii);
	a = V(k32(p, 3));
	tyg_call(p, s_ii, tyg_indirect(tyg_load(p, TYG_PTR, tyg_at_sym(fbump, 0))), &a, 1, NULL, NULL);
	tyg_ret(p, tyg_bin(p, TYG_ADD, tyg_load(p, TYG_I32, tyg_at_sym(bumped, 0)), tyg_param(p, 0)));
	check(tyg_proc_end(p));

	tyg_sym ext = tyg_symbol(m, "cc_ext", TYG_SYM_FUNC | TYG_SYM_GLOBAL);
	p = begin("cc_two_sigs", TYG_SYM_GLOBAL, sig(i64, i64, NULL, NULL, 0));
	tyg_arg as[3] = {V(tyg_param(p, 0)), V(k64(p, 5)), V(0)};
	tyg_val r1 = tyg_call(p, sig(i64, i64, i64, NULL, 0), tyg_direct(ext), as, 2, NULL, NULL);
	as[1] = V(k64(p, 7));
	tyg_val r2 = tyg_call(p, sig(i64, ptr, i64, NULL, 0), tyg_direct(ext), as, 2, NULL, NULL);
	tyg_local l1 = tyg_local_new(p, 8, 8), l2 = tyg_local_new(p, 8, 8);
	tyg_store(p, tyg_at_local(l1, 0), tyg_bin(p, TYG_ADD, r1, r2));
	as[0] = V(tyg_addr_of(p, tyg_at_local(l2, 0)));
	as[1] = V(tyg_addr_of(p, tyg_at_local(l1, 0)));
	as[2] = V(k64(p, 8));
	tyg_call(p, sig(ptr, ptr, ptr, i64, 0), tyg_direct(tyg_symbol(m, "memcpy", TYG_SYM_FUNC | TYG_SYM_GLOBAL | TYG_SYM_FOREIGN)), as, 3, NULL, NULL);
	tyg_ret(p, tyg_load(p, TYG_I64, tyg_at_local(l2, 0)));
	check(tyg_proc_end(p));
}

// int cc_fmt(char *buf, int n) { return snprintf(buf, n, "%d %d %.2f %d:%s", n, (signed char)-5, 2.5f, n * 2, "ok"); }
// double cc_vmix(int n, ...): n groups of (signed char, double, struct P {int a, b;}, long long)
// summed, plus the first char again through a va_copy. A float vararg is fetched as the
// double it was promoted to: native va_arg of F32 reads half of the slot.
// double cc_call_vmix(void): cc_vmix(2, -3, 2.5f, (P){1, 2}, 10LL, 4, 0.25f, (P){5, 6}, -20LL),
// directly and through a pointer in data
static void build_varargs(void) {
	const tyg_type *i8 = tyg_type_int(m, TYG_I8, 1), *i32 = ty(TYG_I32), *i64 = ty(TYG_I64);
	const tyg_type *f32 = ty(TYG_F32), *f64 = ty(TYG_F64), *ptr = tyg_type_ptr(m);
	tyg_field pf[2] = {{NULL, 0}, {NULL, 4}};
	pf[0].type = pf[1].type = i32;
	const tyg_type *pair = tyg_type_record(m, 8, 4, pf, 2);
	tyg_sym fmt = data("cc_fmtstr", 0, TYG_SECTION_RODATA, "%d %d %.2f %d:%s", 17, 1);
	tyg_sym okstr = data("cc_okstr", 0, TYG_SECTION_RODATA, "ok", 3, 1);
	tyg_proc *p = begin("cc_fmt", TYG_SYM_GLOBAL, sig(i32, ptr, i32, NULL, 0));
	const tyg_type *fvt[5] = {i32, i8, f32, i32, ptr};
	tyg_arg fa[8] = {V(tyg_param(p, 0)), V(tyg_convert(p, TYG_SEXT, TYG_I64, tyg_param(p, 1))),
	                 V(tyg_addr_of(p, tyg_at_sym(fmt, 0))), V(tyg_param(p, 1)), V(tyg_iconst(p, TYG_I8, -5)),
	                 V(tyg_fconst(p, TYG_F32, 2.5)), V(tyg_bin(p, TYG_MUL, tyg_param(p, 1), k32(p, 2))),
	                 V(tyg_addr_of(p, tyg_at_sym(okstr, 0)))};
	tyg_sym snp = tyg_symbol(m, "snprintf", TYG_SYM_FUNC | TYG_SYM_GLOBAL | TYG_SYM_FOREIGN);
	tyg_ret(p, tyg_call(p, sig(i32, ptr, i64, ptr, TYG_SIG_VARIADIC), tyg_direct(snp), fa, 8, fvt, NULL));
	check(tyg_proc_end(p));

	tyg_sym vmix = tyg_symbol(m, "cc_vmix", TYG_SYM_FUNC | TYG_SYM_GLOBAL);
	tyg_sig *s_vmix = sig(f64, i32, NULL, NULL, TYG_SIG_VARIADIC);
	p = tyg_proc_begin(m, vmix, s_vmix);
	int64_t vs = tyg_va_list_size(m), align = tyg_va_list_align(m);
	tyg_local ap = tyg_local_new(p, vs, align), ap2 = tyg_local_new(p, vs, align);
	tyg_local acc = tyg_local_new(p, 8, 8), i = tyg_local_new(p, 4, 4);
	tyg_val apv = tyg_addr_of(p, tyg_at_local(ap, 0));
	tyg_va_start(p, apv);
	tyg_va_copy(p, tyg_addr_of(p, tyg_at_local(ap2, 0)), apv);
	tyg_val c0 = tyg_load(p, TYG_I8, tyg_at_val(tyg_va_arg(p, tyg_addr_of(p, tyg_at_local(ap2, 0)), i8), 0));
	tyg_store(p, tyg_at_local(acc, 0), tyg_convert(p, TYG_SITOF, TYG_F64, c0));
	tyg_store(p, tyg_at_local(i, 0), k32(p, 0));
	tyg_block head = tyg_block_new(p), body = tyg_block_new(p), done = tyg_block_new(p);
	tyg_jump(p, head);
	tyg_block_set(p, head);
	tyg_branch(p, tyg_cmp(p, TYG_SLT, tyg_load(p, TYG_I32, tyg_at_local(i, 0)), tyg_param(p, 0)), body, done);
	tyg_block_set(p, body);
	apv = tyg_addr_of(p, tyg_at_local(ap, 0));
	tyg_val c = tyg_load(p, TYG_I8, tyg_at_val(tyg_va_arg(p, apv, i8), 0));
	tyg_val f = tyg_load(p, TYG_F64, tyg_at_val(tyg_va_arg(p, apv, f64), 0));
	tyg_val pp = tyg_va_arg(p, apv, pair);
	tyg_val pab = tyg_bin(p, TYG_ADD, tyg_load(p, TYG_I32, tyg_at_val(pp, 0)), tyg_load(p, TYG_I32, tyg_at_val(pp, 4)));
	tyg_val l = tyg_load(p, TYG_I64, tyg_at_val(tyg_va_arg(p, apv, i64), 0));
	tyg_val s = tyg_bin(p, TYG_FADD, tyg_load(p, TYG_F64, tyg_at_local(acc, 0)), tyg_convert(p, TYG_SITOF, TYG_F64, c));
	s = tyg_bin(p, TYG_FADD, s, f);
	s = tyg_bin(p, TYG_FADD, s, tyg_convert(p, TYG_SITOF, TYG_F64, pab));
	s = tyg_bin(p, TYG_FADD, s, tyg_convert(p, TYG_SITOF, TYG_F64, l));
	tyg_store(p, tyg_at_local(acc, 0), s);
	tyg_store(p, tyg_at_local(i, 0), tyg_bin(p, TYG_ADD, tyg_load(p, TYG_I32, tyg_at_local(i, 0)), k32(p, 1)));
	tyg_jump(p, head);
	tyg_block_set(p, done);
	tyg_ret(p, tyg_load(p, TYG_F64, tyg_at_local(acc, 0)));
	check(tyg_proc_end(p));

	static const unsigned char zero8[8];
	tyg_sym vptr = data("cc_vptr", 0, TYG_SECTION_DATA, zero8, 8, 8);
	check(tyg_data_reloc(m, vptr, 0, 8, vmix, 0));
	p = begin("cc_call_vmix", TYG_SYM_GLOBAL, sig(f64, NULL, NULL, NULL, 0));
	tyg_local p1 = tyg_local_new(p, 8, 4), p2 = tyg_local_new(p, 8, 4);
	tyg_store(p, tyg_at_local(p1, 0), k32(p, 1));
	tyg_store(p, tyg_at_local(p1, 4), k32(p, 2));
	tyg_store(p, tyg_at_local(p2, 0), k32(p, 5));
	tyg_store(p, tyg_at_local(p2, 4), k32(p, 6));
	const tyg_type *vt[8] = {i8, f32, pair, i64, i8, f32, pair, i64};
	tyg_arg va[9] = {V(k32(p, 2)), V(tyg_iconst(p, TYG_I8, -3)), V(tyg_fconst(p, TYG_F32, 2.5)), M(tyg_at_local(p1, 0)), V(k64(p, 10)),
	                 V(tyg_iconst(p, TYG_I8, 4)), V(tyg_fconst(p, TYG_F32, 0.25)), M(tyg_at_local(p2, 0)), V(k64(p, -20))};
	tyg_val r1 = tyg_call(p, s_vmix, tyg_direct(vmix), va, 9, vt, NULL);
	tyg_val r2 = tyg_call(p, s_vmix, tyg_indirect(tyg_load(p, TYG_PTR, tyg_at_sym(vptr, 0))), va, 9, vt, NULL);
	tyg_ret(p, tyg_bin(p, TYG_FADD, r1, r2));
	check(tyg_proc_end(p));
}

// struct M { long long a; double b; };  struct B { long long a, b, c; };
// struct M cc_mk_mix(long long a, double b) { return (M){a, b}; }
// struct B cc_mk_big(long long a) { return (B){a, a + 1, a + 2}; }
// long long cc_sum_big(struct B b, struct M m) { return b.a + b.b + b.c + m.a + (long long)m.b; }
// long long cc_use_structs(long long a): the results of cc_mk_big(a) and cc_mk_mix(a, 0.5) in
// locals passed on to cc_sum_big; cc_mk_big(a) once more with its result ignored, cc_note(a)
static void build_structs(void) {
	const tyg_type *i64 = ty(TYG_I64), *f64 = ty(TYG_F64);
	tyg_field mf[2] = {{NULL, 0}, {NULL, 8}}, bf[3] = {{NULL, 0}, {NULL, 8}, {NULL, 16}};
	mf[0].type = bf[0].type = bf[1].type = bf[2].type = i64;
	mf[1].type = f64;
	const tyg_type *mix = tyg_type_record(m, 16, 8, mf, 2), *big = tyg_type_record(m, 24, 8, bf, 3);
	tyg_sym mkmix = tyg_symbol(m, "cc_mk_mix", TYG_SYM_FUNC | TYG_SYM_GLOBAL), mkbig = tyg_symbol(m, "cc_mk_big", TYG_SYM_FUNC | TYG_SYM_GLOBAL);
	tyg_sig *s_mkmix = sig(mix, i64, f64, NULL, 0), *s_mkbig = sig(big, i64, NULL, NULL, 0);
	tyg_proc *p = tyg_proc_begin(m, mkmix, s_mkmix);
	tyg_local r = tyg_local_new(p, 16, 8);
	tyg_store(p, tyg_at_local(r, 0), tyg_param(p, 0));
	tyg_store(p, tyg_at_local(r, 8), tyg_param(p, 1));
	tyg_ret_mem(p, tyg_at_local(r, 0));
	check(tyg_proc_end(p));
	p = tyg_proc_begin(m, mkbig, s_mkbig);
	r = tyg_local_new(p, 24, 8);
	for (int k = 0; k < 3; k++) tyg_store(p, tyg_at_local(r, 8 * k), tyg_bin(p, TYG_ADD, tyg_param(p, 0), k64(p, k)));
	tyg_ret_mem(p, tyg_at_local(r, 0));
	check(tyg_proc_end(p));

	tyg_sym sumbig = tyg_symbol(m, "cc_sum_big", TYG_SYM_FUNC | TYG_SYM_GLOBAL);
	tyg_sig *s_sumbig = sig(i64, big, mix, NULL, 0);
	p = tyg_proc_begin(m, sumbig, s_sumbig);
	tyg_val b = tyg_param(p, 0), mm = tyg_param(p, 1), s = tyg_load(p, TYG_I64, tyg_at_val(mm, 0));
	for (int k = 0; k < 3; k++) s = tyg_bin(p, TYG_ADD, s, tyg_load(p, TYG_I64, tyg_at_val(b, 8 * k)));
	tyg_ret(p, tyg_bin(p, TYG_ADD, s, tyg_convert(p, TYG_FTOSI, TYG_I64, tyg_load(p, TYG_F64, tyg_at_val(mm, 8)))));
	check(tyg_proc_end(p));

	p = begin("cc_use_structs", TYG_SYM_GLOBAL, sig(i64, i64, NULL, NULL, 0));
	tyg_local lb = tyg_local_new(p, 24, 8), lm = tyg_local_new(p, 16, 8);
	tyg_addr ab = tyg_at_local(lb, 0), am = tyg_at_local(lm, 0);
	tyg_arg a[2] = {V(tyg_param(p, 0)), V(tyg_fconst(p, TYG_F64, 0.5))};
	tyg_call(p, s_mkbig, tyg_direct(mkbig), a, 1, NULL, &ab);
	tyg_call(p, s_mkbig, tyg_direct(mkbig), a, 1, NULL, NULL);
	tyg_call(p, s_mkmix, tyg_direct(mkmix), a, 2, NULL, &am);
	tyg_call(p, sig(ty(TYG_VOID), i64, NULL, NULL, 0), tyg_direct(tyg_symbol(m, "cc_note", TYG_SYM_FUNC | TYG_SYM_GLOBAL)), a, 1, NULL, NULL);
	tyg_arg sa[2] = {M(ab), M(am)};
	tyg_ret(p, tyg_call(p, s_sumbig, tyg_direct(sumbig), sa, 2, NULL, NULL));
	check(tyg_proc_end(p));
}

// long long cc_sj(long long x): a local and a value live across setjmp(cc_jmpbuf); the first
// time it counts the local up and calls cc_jump(cc_jmpbuf, 7), which longjmps back. The C
// output calls the header's setjmp macro, which each C compiler expands to its own CRT call.
// An object calls the CRT's function: Windows' _setjmp also takes the frame to unwind to,
// and a null frame makes its longjmp restore the registers without unwinding.
static void build_setjmp(void) {
	const tyg_type *i32 = ty(TYG_I32), *i64 = ty(TYG_I64), *ptr = tyg_type_ptr(m);
	tyg_sym jb = data("cc_jmpbuf", 0, TYG_SECTION_BSS, NULL, 512, 16);
	tyg_proc *p = begin("cc_sj", TYG_SYM_GLOBAL, sig(i64, i64, NULL, NULL, 0));
	tyg_local cnt = tyg_local_new(p, 8, 8);
	tyg_val k = tyg_bin(p, TYG_MUL, tyg_param(p, 0), k64(p, 3));
	tyg_store(p, tyg_at_local(cnt, 0), tyg_param(p, 0));
	tyg_arg a[2] = {V(tyg_addr_of(p, tyg_at_sym(jb, 0))), V(k32(p, 7))};
	int c = module_target.output == TYG_OUTPUT_C, win = !c && module_target.os == TYG_OS_WINDOWS;
	if (c) tyg_c_header(m, "#include <setjmp.h>");
	tyg_sym sj = tyg_symbol(m, win ? "_setjmp" : "setjmp", TYG_SYM_FUNC | TYG_SYM_GLOBAL | (c ? TYG_SYM_DECLARED : TYG_SYM_FOREIGN));
	tyg_arg sa[2] = {a[0], V(k64(p, 0))};
	tyg_val r = tyg_call(p, sig(i32, ptr, win ? ptr : NULL, NULL, TYG_SIG_RETURNS_TWICE), tyg_direct(sj), sa, 1 + win, NULL, NULL);
	tyg_block first = tyg_block_new(p), back = tyg_block_new(p);
	tyg_branch(p, tyg_cmp(p, TYG_EQ, r, k32(p, 0)), first, back);
	tyg_block_set(p, first);
	tyg_store(p, tyg_at_local(cnt, 0), tyg_bin(p, TYG_ADD, tyg_load(p, TYG_I64, tyg_at_local(cnt, 0)), k64(p, 1)));
	tyg_sym jump = tyg_symbol(m, "cc_jump", TYG_SYM_FUNC | TYG_SYM_GLOBAL);
	tyg_call(p, sig(ty(TYG_VOID), ptr, i32, NULL, TYG_SIG_NORETURN), tyg_direct(jump), a, 2, NULL, NULL);
	tyg_block_set(p, back);
	tyg_val s = tyg_bin(p, TYG_ADD, k, tyg_convert(p, TYG_SEXT, TYG_I64, r));
	tyg_ret(p, tyg_bin(p, TYG_ADD, s, tyg_load(p, TYG_I64, tyg_at_local(cnt, 0))));
	check(tyg_proc_end(p));
}

// Step 4: atomics, intrinsics, alloca, long double.

static const tyg_scalar int_scalars[4] = {TYG_I8, TYG_I16, TYG_I32, TYG_I64};
static const char *const rmw_names[7] = {"xchg", "add", "sub", "and", "or", "xor", "nand"};

// T tg_rmw_<op>_<bits>(T *p, T v): the old *p, for each operation and width; T is unsigned
// T tg_cas_<bits>(T *p, T expected, T desired, int32_t *ok): the old *p
// T tg_aload_<bits>(T *p); void tg_astore_<bits>(T *p, T v), also for double as f64
// void tg_fence_pair(int64_t *p, int64_t a, int64_t b) { p[0] = a; fence; p[1] = b; }
static void build_atomics(void) {
	const tyg_type *ptr = tyg_type_ptr(m);
	char name[64];
	for (int w = 0; w < 4; w++) {
		tyg_scalar s = int_scalars[w];
		const tyg_type *u = tyg_type_int(m, s, 0);
		int bits = 8 << w;
		for (int op = 0; op < 7; op++) {
			snprintf(name, sizeof(name), "tg_rmw_%s_%d", rmw_names[op], bits);
			tyg_proc *p = begin(name, TYG_SYM_GLOBAL, sig(u, ptr, u, NULL, 0));
			tyg_ret(p, tyg_atomic_rmw(p, (tyg_rmw)op, tyg_at_val(tyg_param(p, 0), 0), tyg_param(p, 1)));
			check(tyg_proc_end(p));
		}
		const tyg_type *ps[4] = {ptr, u, u, ptr};
		snprintf(name, sizeof(name), "tg_cas_%d", bits);
		tyg_proc *p = begin(name, TYG_SYM_GLOBAL, tyg_sig_new(m, u, ps, 4, 0));
		tyg_val ok = 0;
		tyg_val old = tyg_atomic_cas(p, tyg_at_val(tyg_param(p, 0), 0), tyg_param(p, 1), tyg_param(p, 2), &ok);
		tyg_store(p, tyg_at_val(tyg_param(p, 3), 0), tyg_convert(p, TYG_ZEXT, TYG_I32, ok));
		tyg_ret(p, old);
		check(tyg_proc_end(p));
	}
	for (int k = 0; k < 3; k++) {
		tyg_scalar s = k == 0 ? TYG_I32 : k == 1 ? TYG_I64 : TYG_F64;
		const char *suffix = k == 0 ? "32" : k == 1 ? "64" : "f64";
		snprintf(name, sizeof(name), "tg_aload_%s", suffix);
		tyg_proc *p = begin(name, TYG_SYM_GLOBAL, sig(ty(s), ptr, NULL, NULL, 0));
		tyg_ret(p, tyg_atomic_load(p, s, tyg_at_val(tyg_param(p, 0), 0)));
		check(tyg_proc_end(p));
		snprintf(name, sizeof(name), "tg_astore_%s", suffix);
		p = begin(name, TYG_SYM_GLOBAL, sig(ty(TYG_VOID), ptr, ty(s), NULL, 0));
		tyg_atomic_store(p, tyg_at_val(tyg_param(p, 0), 0), tyg_param(p, 1));
		tyg_ret_void(p);
		check(tyg_proc_end(p));
	}
	tyg_proc *p = begin("tg_fence_pair", TYG_SYM_GLOBAL, sig(ty(TYG_VOID), ptr, ty(TYG_I64), ty(TYG_I64), 0));
	tyg_store(p, tyg_at_val(tyg_param(p, 0), 0), tyg_param(p, 1));
	tyg_fence(p);
	tyg_store(p, tyg_at_val(tyg_param(p, 0), 8), tyg_param(p, 2));
	tyg_ret_void(p);
	check(tyg_proc_end(p));
}

// T tg_<op>_<bits>(T x) for bswap, popcount, ctz and clz at each width, T unsigned; float tg_sqrt_f32(float),
// double tg_sqrt_f64(double); void *tg_frame_addr(void) and void *tg_ret_addr(void), after a
// cpu relax. In C, TYG_STACK_POINTER fails the procedure.
static void build_intrinsics(int c_output) {
	static const char *const names[4] = {"bswap", "popcount", "ctz", "clz"};
	static const tyg_intrinsic ops[4] = {TYG_BSWAP, TYG_POPCOUNT, TYG_CTZ, TYG_CLZ};
	char name[64];
	for (int op = 0; op < 4; op++) {
		for (int w = 0; w < 4; w++) {
			const tyg_type *u = tyg_type_int(m, int_scalars[w], 0);
			snprintf(name, sizeof(name), "tg_%s_%d", names[op], 8 << w);
			tyg_proc *p = begin(name, TYG_SYM_GLOBAL, sig(u, u, NULL, NULL, 0));
			tyg_ret(p, tyg_intrin(p, ops[op], tyg_param(p, 0)));
			check(tyg_proc_end(p));
		}
	}
	for (int k = 0; k < 2; k++) {
		tyg_scalar s = k ? TYG_F64 : TYG_F32;
		tyg_proc *p = begin(k ? "tg_sqrt_f64" : "tg_sqrt_f32", TYG_SYM_GLOBAL, sig(ty(s), ty(s), NULL, NULL, 0));
		tyg_ret(p, tyg_intrin(p, TYG_SQRT, tyg_param(p, 0)));
		check(tyg_proc_end(p));
	}
	for (int k = 0; k < 2; k++) {
		tyg_proc *p = begin(k ? "tg_ret_addr" : "tg_frame_addr", TYG_SYM_GLOBAL, sig(tyg_type_ptr(m), NULL, NULL, NULL, 0));
		tyg_intrin(p, TYG_CPU_RELAX, 0);
		tyg_ret(p, tyg_intrin(p, k ? TYG_RETURN_ADDRESS : TYG_FRAME_ADDRESS, 0));
		check(tyg_proc_end(p));
	}
	if (c_output) {
		tyg_proc *p = begin("tg_stack_save", TYG_SYM_GLOBAL, sig(ty(TYG_VOID), NULL, NULL, NULL, 0));
		tyg_intrin(p, TYG_STACK_RESTORE, tyg_intrin(p, TYG_STACK_POINTER, 0));
		tyg_ret_void(p);
		if (tyg_proc_end(p) == 0 || strstr(tyg_error(m), "stack save and restore are not supported") == NULL) {
			fprintf(stderr, "cgen.c: stack save did not fail: %s\n", tyg_error(m) ? tyg_error(m) : "no error");
			exit(1);
		}
	}
}

// int64_t tg_alloca_loop(int64_t n, int32_t iters, void **ptrs): iters times n bytes aligned
// to 64, each set to its number from 1 and kept in ptrs; then the sum of the first and last
// byte of each, plus 1 << 32 if one is not aligned
static void build_alloca(void) {
	const tyg_type *ptr = tyg_type_ptr(m), *i64 = ty(TYG_I64);
	tyg_proc *p = begin("tg_alloca_loop", TYG_SYM_GLOBAL, sig(i64, i64, ty(TYG_I32), ptr, 0));
	tyg_val n = tyg_param(p, 0), iters = tyg_param(p, 1), ptrs = tyg_param(p, 2);
	tyg_local i = tyg_local_new(p, 4, 4), sum = tyg_local_new(p, 8, 8);
	tyg_store(p, tyg_at_local(sum, 0), k64(p, 0));
	for (int pass = 0; pass < 2; pass++) {
		tyg_block head = tyg_block_new(p), body = tyg_block_new(p), done = tyg_block_new(p);
		tyg_store(p, tyg_at_local(i, 0), k32(p, 0));
		tyg_jump(p, head);
		tyg_block_set(p, head);
		tyg_val iv = tyg_load(p, TYG_I32, tyg_at_local(i, 0));
		tyg_branch(p, tyg_cmp(p, TYG_SLT, iv, iters), body, done);
		tyg_block_set(p, body);
		tyg_addr slot = tyg_at_val(tyg_ptr_add(p, ptrs, tyg_bin(p, TYG_MUL, tyg_convert(p, TYG_SEXT, TYG_I64, iv), k64(p, 8))), 0);
		if (pass == 0) {
			tyg_val a = tyg_alloca(p, n, 64);
			tyg_set_dyn(p, a, tyg_bin(p, TYG_ADD, iv, k32(p, 1)), n);
			tyg_store(p, slot, a);
		} else {
			tyg_val a = tyg_load(p, TYG_PTR, slot);
			tyg_val first = tyg_load(p, TYG_I8, tyg_at_val(a, 0));
			tyg_val last = tyg_load(p, TYG_I8, tyg_at_val(tyg_ptr_add(p, a, n), -1));
			tyg_val s = tyg_bin(p, TYG_ADD, tyg_convert(p, TYG_ZEXT, TYG_I64, first), tyg_convert(p, TYG_ZEXT, TYG_I64, last));
			tyg_val bad = tyg_convert(p, TYG_ZEXT, TYG_I64, tyg_cmp(p, TYG_NE, tyg_bin(p, TYG_AND, tyg_convert(p, TYG_PTRTOINT, TYG_I64, a), k64(p, 63)), k64(p, 0)));
			s = tyg_bin(p, TYG_ADD, s, tyg_bin(p, TYG_SHL, bad, k64(p, 32)));
			tyg_store(p, tyg_at_local(sum, 0), tyg_bin(p, TYG_ADD, tyg_load(p, TYG_I64, tyg_at_local(sum, 0)), s));
		}
		tyg_store(p, tyg_at_local(i, 0), tyg_bin(p, TYG_ADD, iv, k32(p, 1)));
		tyg_jump(p, head);
		tyg_block_set(p, done);
	}
	tyg_ret(p, tyg_load(p, TYG_I64, tyg_at_local(sum, 0)));
	check(tyg_proc_end(p));
}

// long double tg_ld_<op>(long double a, long double b) for add, sub, mul, div, and neg of a
// int32_t tg_ld_cmp(long double a, long double b): bit i is ==, !=, <, <=, >, >= in turn
// long double tg_ld_from_<X>(X v) and X tg_ld_to_<X>(long double x) for X in i32 i64 u64 f32 f64
// long double tg_ld_call(long double a): tg_ld_add(a, tg_ld_neg(a) - 1) through calls, = -1
static void build_long_double(void) {
	static const char *const bin_names[4] = {"add", "sub", "mul", "div"};
	static const tyg_binop bin_ops[4] = {TYG_FADD, TYG_FSUB, TYG_FMUL, TYG_FDIV};
	static const struct { const char *name; tyg_scalar s; int sgn; } xs[5] = {
		{"i32", TYG_I32, 1}, {"i64", TYG_I64, 1}, {"u64", TYG_I64, 0}, {"f32", TYG_F32, 0}, {"f64", TYG_F64, 0},
	};
	const tyg_type *ld = ty(TYG_F80);
	int64_t size = tyg_type_size(ld), align = tyg_type_align(ld);
	char name[64];
	tyg_sym syms[5];
	for (int op = 0; op < 5; op++) {
		snprintf(name, sizeof(name), "tg_ld_%s", op < 4 ? bin_names[op] : "neg");
		syms[op] = tyg_symbol(m, name, TYG_SYM_FUNC | TYG_SYM_GLOBAL);
		tyg_proc *p = tyg_proc_begin(m, syms[op], sig(ld, ld, op < 4 ? ld : NULL, NULL, 0));
		tyg_local r = tyg_local_new(p, size, align);
		if (op < 4) tyg_ld_bin(p, bin_ops[op], tyg_at_local(r, 0), tyg_at_val(tyg_param(p, 0), 0), tyg_at_val(tyg_param(p, 1), 0));
		else tyg_ld_neg(p, tyg_at_local(r, 0), tyg_at_val(tyg_param(p, 0), 0));
		tyg_ret_mem(p, tyg_at_local(r, 0));
		check(tyg_proc_end(p));
	}
	tyg_proc *p = begin("tg_ld_cmp", TYG_SYM_GLOBAL, sig(ty(TYG_I32), ld, ld, NULL, 0));
	tyg_val bits = k32(p, 0);
	for (int c = 0; c < 6; c++) {
		tyg_val one = tyg_convert(p, TYG_ZEXT, TYG_I32, tyg_ld_cmp(p, (tyg_cond)(TYG_FEQ + c), tyg_at_val(tyg_param(p, 0), 0), tyg_at_val(tyg_param(p, 1), 0)));
		bits = tyg_bin(p, TYG_OR, bits, tyg_bin(p, TYG_SHL, one, k32(p, c)));
	}
	tyg_ret(p, bits);
	check(tyg_proc_end(p));
	for (int k = 0; k < 5; k++) {
		int fl = xs[k].s == TYG_F32 || xs[k].s == TYG_F64;
		const tyg_type *xt = fl ? ty(xs[k].s) : tyg_type_int(m, xs[k].s, xs[k].sgn);
		snprintf(name, sizeof(name), "tg_ld_from_%s", xs[k].name);
		p = begin(name, TYG_SYM_GLOBAL, sig(ld, xt, NULL, NULL, 0));
		tyg_local r = tyg_local_new(p, size, align);
		tyg_ld_from(p, fl ? TYG_FEXT : xs[k].sgn ? TYG_SITOF : TYG_UITOF, tyg_at_local(r, 0), tyg_param(p, 0));
		tyg_ret_mem(p, tyg_at_local(r, 0));
		check(tyg_proc_end(p));
		snprintf(name, sizeof(name), "tg_ld_to_%s", xs[k].name);
		p = begin(name, TYG_SYM_GLOBAL, sig(xt, ld, NULL, NULL, 0));
		tyg_ret(p, tyg_ld_to(p, fl ? TYG_FTRUNC : xs[k].sgn ? TYG_FTOSI : TYG_FTOUI, xs[k].s, tyg_at_val(tyg_param(p, 0), 0)));
		check(tyg_proc_end(p));
	}
	tyg_sig *s_un = sig(ld, ld, NULL, NULL, 0), *s_bin = sig(ld, ld, ld, NULL, 0);
	p = begin("tg_ld_call", TYG_SYM_GLOBAL, s_un);
	tyg_local n = tyg_local_new(p, size, align), one = tyg_local_new(p, size, align), r = tyg_local_new(p, size, align);
	tyg_addr an = tyg_at_local(n, 0), ar = tyg_at_local(r, 0);
	tyg_arg a[2] = {M(tyg_at_val(tyg_param(p, 0), 0)), M(an)};
	tyg_call(p, s_un, tyg_direct(syms[4]), a, 1, NULL, &an);
	tyg_ld_from(p, TYG_SITOF, tyg_at_local(one, 0), k32(p, 1));
	tyg_ld_bin(p, TYG_FSUB, an, an, tyg_at_local(one, 0));
	tyg_call(p, s_bin, tyg_direct(syms[0]), a, 2, NULL, &ar);
	tyg_ret_mem(p, ar);
	check(tyg_proc_end(p));
}

// Step 6: debug names and types. Locals and parameters with tyg_debug_var/param become C
// variables of the debug types; the results show that the renaming changes nothing.

// A local of `size` bytes with a debug variable of type t on it.
static tyg_local dvar(tyg_proc *p, const char *name, const tyg_type *t, int64_t size, int64_t align) {
	tyg_local l = tyg_local_new(p, size, align);
	tyg_debug_var(p, name, t, tyg_at_local(l, 0), file, 60);
	return l;
}

static tyg_val ld64(tyg_proc *p, tyg_local l, int64_t off) { return tyg_load(p, TYG_I64, tyg_at_local(l, off)); }
static tyg_val add(tyg_proc *p, tyg_val a, tyg_val b) { return tyg_bin(p, TYG_ADD, a, b); }

// Pointers, which the C declares as char * (see tg_c_pointers in cgen.c):
// int64_t tg_p_back(char *q, int64_t i): q[i - 3] << 16 | (q - -i)[1] << 8 | (i < 0 ? q : q + i)[0]
// int64_t tg_p_cmp(char *a, char *b): (a - b) * 4 + (a < b) * 2 + (a == b)
// struct Ref { unsigned char *base; int64_t len; };
// int64_t tg_p_loop(struct Ref *r): for (i in a local) r->base[i]++, summed, the base reloaded each time
// int64_t tg_p_asint(char *q): tg_b64_add(q, 8), a pointer passed as an integer
static void build_pointers(void) {
	const tyg_type *ptr = tyg_type_ptr(m), *i64 = ty(TYG_I64);
	tyg_proc *p = begin("tg_p_back", TYG_SYM_GLOBAL, sig(i64, ptr, i64, NULL, 0));
	tyg_val q = tyg_param(p, 0), i = tyg_param(p, 1);
	tyg_val r = tyg_ptr_add(p, q, i);
	tyg_val x = tyg_convert(p, TYG_ZEXT, TYG_I64, tyg_load(p, TYG_I8, tyg_at_val(r, -3)));
	tyg_val r2 = tyg_ptr_add(p, q, tyg_bin(p, TYG_SUB, k64(p, 0), tyg_bin(p, TYG_SUB, k64(p, 0), i)));
	tyg_val y = tyg_convert(p, TYG_ZEXT, TYG_I64, tyg_load(p, TYG_I8, tyg_at_val(r2, 1)));
	tyg_val r3 = tyg_select(p, tyg_cmp(p, TYG_SLT, i, k64(p, 0)), q, r);
	tyg_val z = tyg_convert(p, TYG_ZEXT, TYG_I64, tyg_load(p, TYG_I8, tyg_at_val(r3, 0)));
	tyg_val xy = add(p, tyg_bin(p, TYG_SHL, x, k64(p, 16)), tyg_bin(p, TYG_SHL, y, k64(p, 8)));
	tyg_ret(p, add(p, xy, z));
	check(tyg_proc_end(p));

	p = begin("tg_p_cmp", TYG_SYM_GLOBAL, sig(i64, ptr, ptr, NULL, 0));
	tyg_val a = tyg_param(p, 0), b = tyg_param(p, 1);
	tyg_val d = tyg_bin(p, TYG_MUL, tyg_ptr_diff(p, a, b), k64(p, 4));
	tyg_val lt = tyg_convert(p, TYG_ZEXT, TYG_I64, tyg_cmp(p, TYG_ULT, a, b));
	tyg_val eq = tyg_convert(p, TYG_ZEXT, TYG_I64, tyg_cmp(p, TYG_EQ, a, b));
	tyg_ret(p, add(p, add(p, d, tyg_bin(p, TYG_MUL, lt, k64(p, 2))), eq));
	check(tyg_proc_end(p));

	p = begin("tg_p_loop", TYG_SYM_GLOBAL, sig(i64, ptr, NULL, NULL, 0));
	tyg_val ref = tyg_param(p, 0);
	tyg_local li = tyg_local_new(p, 8, 8), ls = tyg_local_new(p, 8, 8);
	tyg_block head = tyg_block_new(p), body = tyg_block_new(p), done = tyg_block_new(p);
	tyg_store(p, tyg_at_local(li, 0), k64(p, 0));
	tyg_store(p, tyg_at_local(ls, 0), k64(p, 0));
	tyg_jump(p, head);
	tyg_block_set(p, head);
	i = ld64(p, li, 0);
	tyg_branch(p, tyg_cmp(p, TYG_SLT, i, tyg_load(p, TYG_I64, tyg_at_val(ref, 8))), body, done);
	tyg_block_set(p, body);
	tyg_val e = tyg_ptr_add(p, tyg_load(p, TYG_PTR, tyg_at_val(ref, 0)), i);
	tyg_val e1 = add(p, tyg_load(p, TYG_I8, tyg_at_val(e, 0)), tyg_iconst(p, TYG_I8, 1));
	tyg_store(p, tyg_at_val(e, 0), e1);
	tyg_store(p, tyg_at_local(ls, 0), add(p, ld64(p, ls, 0), tyg_convert(p, TYG_ZEXT, TYG_I64, e1)));
	tyg_store(p, tyg_at_local(li, 0), add(p, i, k64(p, 1)));
	tyg_jump(p, head);
	tyg_block_set(p, done);
	tyg_ret(p, ld64(p, ls, 0));
	check(tyg_proc_end(p));

	p = begin("tg_p_asint", TYG_SYM_GLOBAL, sig(i64, ptr, NULL, NULL, 0));
	tyg_arg as[2] = {V(tyg_convert(p, TYG_PTRTOINT, TYG_I64, tyg_param(p, 0))), V(k64(p, 8))};
	tyg_ret(p, tyg_call(p, sig(i64, i64, i64, NULL, 0), tyg_direct(tyg_symbol(m, "tg_b64_add", TYG_SYM_FUNC | TYG_SYM_GLOBAL)), as, 2, NULL, NULL));
	check(tyg_proc_end(p));
}

// long long dbg_scalars(long long a, int b): `a` a named local, `b` stored to an 8 byte
// local its 4 byte type does not fill, so the C parameter takes the name; locals named
// total, int (a keyword), v1 (a value's name), and total again in a nested scope.
// returns a + b + 2b + 7 + 200 + (long long)(1.5 * 2) + 1 - 3 + 100
// struct Point { int x, y; } by value: long long dbg_point(struct Point pt) { return pt.x - pt.y; }
// long long dbg_node(long long x): a struct Node with a nested record, an array, an enum
// and a pointer to another Node; a typedef'd local; a bitfield and a packed record, which
// stay byte arrays; a struct Extra of the other kinds of types. Returns
// x + 1 + 2 + 3(x + 2) + 2 + 5 + 3 + 0xab + 2x + 1000.
static void build_debug(void) {
	const tyg_type *ll = tyg_type_base(m, "long long", 8, TYG_DT_SIGNED), *in = tyg_type_base(m, "int", 4, TYG_DT_SIGNED);
	const tyg_type *uc = tyg_type_base(m, "unsigned char", 1, TYG_DT_UNSIGNED_CHAR), *dbl = tyg_type_base(m, "double", 8, TYG_DT_FLOAT);
	const tyg_type *bl = tyg_type_base(m, "bool", 1, TYG_DT_BOOL), *i16 = tyg_type_base(m, "i16", 2, TYG_DT_SIGNED);
	const tyg_type *ui = tyg_type_base(m, "unsigned int", 4, TYG_DT_UNSIGNED);
	tyg_proc *p = begin("dbg_scalars", TYG_SYM_GLOBAL, sig(ty(TYG_I64), ty(TYG_I64), ty(TYG_I32), NULL, 0));
	tyg_local la = tyg_local_new(p, 8, 8), lb = tyg_local_new(p, 8, 8);
	tyg_store(p, tyg_at_local(la, 0), tyg_param(p, 0));
	tyg_store(p, tyg_at_local(lb, 0), tyg_param(p, 1));
	tyg_debug_param(p, "a", ll, tyg_at_local(la, 0), file, 50);
	tyg_debug_param(p, "b", in, tyg_at_local(lb, 0), file, 50);
	tyg_val b = tyg_convert(p, TYG_SEXT, TYG_I64, tyg_load(p, TYG_I32, tyg_at_local(lb, 0)));
	tyg_local total = dvar(p, "total", ll, 8, 8), kw = dvar(p, "int", in, 4, 4), v1 = dvar(p, "v1", ll, 8, 8);
	tyg_local u = dvar(p, "byte", uc, 1, 1), d = dvar(p, "ratio", dbl, 8, 8), f = dvar(p, "flag", bl, 1, 1), s = dvar(p, "small", i16, 2, 2);
	tyg_store(p, tyg_at_local(total, 0), add(p, ld64(p, la, 0), b));
	tyg_store(p, tyg_at_local(kw, 0), tyg_bin(p, TYG_MUL, tyg_load(p, TYG_I32, tyg_at_local(lb, 0)), k32(p, 2)));
	tyg_store(p, tyg_at_local(v1, 0), k64(p, 7));
	tyg_store(p, tyg_at_local(u, 0), tyg_iconst(p, TYG_I8, 200));
	tyg_store(p, tyg_at_local(d, 0), tyg_fconst(p, TYG_F64, 1.5));
	tyg_store(p, tyg_at_local(f, 0), tyg_iconst(p, TYG_I8, 1));
	tyg_store(p, tyg_at_local(s, 0), tyg_iconst(p, TYG_I16, -3));
	tyg_val r = add(p, ld64(p, total, 0), tyg_convert(p, TYG_SEXT, TYG_I64, tyg_load(p, TYG_I32, tyg_at_local(kw, 0))));
	r = add(p, r, ld64(p, v1, 0));
	r = add(p, r, tyg_convert(p, TYG_ZEXT, TYG_I64, tyg_load(p, TYG_I8, tyg_at_local(u, 0))));
	tyg_val two = tyg_fconst(p, TYG_F64, 2.0);
	r = add(p, r, tyg_convert(p, TYG_FTOSI, TYG_I64, tyg_bin(p, TYG_FMUL, tyg_load(p, TYG_F64, tyg_at_local(d, 0)), two)));
	r = add(p, r, tyg_convert(p, TYG_ZEXT, TYG_I64, tyg_load(p, TYG_I8, tyg_at_local(f, 0))));
	r = add(p, r, tyg_convert(p, TYG_SEXT, TYG_I64, tyg_load(p, TYG_I16, tyg_at_local(s, 0))));
	tyg_scope_begin(p);
	tyg_local inner = dvar(p, "total", ll, 8, 8);
	tyg_store(p, tyg_at_local(inner, 0), k64(p, 100));
	r = add(p, r, ld64(p, inner, 0));
	tyg_scope_end(p);
	tyg_ret(p, r);
	check(tyg_proc_end(p));

	tyg_type *point = tyg_type_record_begin(m, TYG_DT_STRUCT, "Point", file, 40);
	tyg_type_member(m, point, "x", in, 0);
	tyg_type_member(m, point, "y", in, 4);
	tyg_type_record_complete(m, point, 8, 4);
	tyg_field pf[2] = {{NULL, 0}, {NULL, 4}};
	pf[0].type = pf[1].type = ty(TYG_I32);
	p = begin("dbg_point", TYG_SYM_GLOBAL, sig(ty(TYG_I64), tyg_type_record(m, 8, 4, pf, 2), NULL, NULL, 0));
	tyg_val pt = tyg_param(p, 0);
	tyg_debug_param(p, "pt", point, tyg_at_val(pt, 0), file, 41);
	tyg_val dx = tyg_bin(p, TYG_SUB, tyg_load(p, TYG_I32, tyg_at_val(pt, 0)), tyg_load(p, TYG_I32, tyg_at_val(pt, 4)));
	tyg_ret(p, tyg_convert(p, TYG_SEXT, TYG_I64, dx));
	check(tyg_proc_end(p));

	tyg_type *color = tyg_type_enum(m, "Color", ui, file, 42);
	tyg_type_enumerator(m, color, "red", 0);
	tyg_type_enumerator(m, color, "green", 1);
	tyg_type_enumerator(m, color, "blue", 2);
	tyg_type *node = tyg_type_record_begin(m, TYG_DT_STRUCT, "Node", file, 43);
	tyg_type_member(m, node, "value", ll, 0);
	tyg_type_member(m, node, "pos", point, 8);
	tyg_type_member(m, node, "arr", tyg_type_array(m, in, 3), 16);
	tyg_type_member(m, node, "color", color, 28);
	tyg_type_member(m, node, "next", tyg_type_ptr_to(m, node), 32);
	tyg_type_record_complete(m, node, 40, 8);
	tyg_type *bits = tyg_type_record_begin(m, TYG_DT_STRUCT, "Bits", file, 44);
	tyg_type_bitfield(m, bits, "lo", ui, 0, 3);
	tyg_type_bitfield(m, bits, "hi", ui, 3, 5);
	tyg_type_record_complete(m, bits, 4, 4);
	tyg_type *packed = tyg_type_record_begin(m, TYG_DT_STRUCT, "Packed", file, 45);
	tyg_type_member(m, packed, "tag", uc, 0);
	tyg_type_member(m, packed, "value", ll, 1);
	tyg_type_record_complete(m, packed, 9, 1);
	const tyg_type *count = tyg_type_typedef(m, "Count", ll, file, 46);
	// struct Extra { union Num { int i; float f; } num; Small small; long long (*fn)(long long);
	// const char *name; NodeP link; struct Bits *bits; int int; }, Small a 1 byte enum
	tyg_type *num = tyg_type_record_begin(m, TYG_DT_UNION, "Num", file, 47), *small = tyg_type_enum(m, "Small", uc, file, 47);
	tyg_type_member(m, num, "i", in, 0);
	tyg_type_member(m, num, "f", tyg_type_base(m, "float", 4, TYG_DT_FLOAT), 0);
	tyg_type_record_complete(m, num, 4, 4);
	tyg_type_enumerator(m, small, "tiny", 1);
	tyg_type *extra = tyg_type_record_begin(m, TYG_DT_STRUCT, "Extra", file, 47);
	tyg_type_member(m, extra, "num", num, 0);
	tyg_type_member(m, extra, "small", small, 4);
	tyg_type_member(m, extra, "fn", tyg_type_ptr_to(m, tyg_type_func(m, ll, &ll, 1, 0)), 8);
	tyg_type_member(m, extra, "name", tyg_type_ptr_to(m, tyg_type_const(m, tyg_type_base(m, "char", 1, TYG_DT_SIGNED_CHAR))), 16);
	tyg_type_member(m, extra, "link", tyg_type_typedef(m, "NodeP", tyg_type_ptr_to(m, node), file, 47), 24);
	tyg_type_member(m, extra, "bits", tyg_type_ptr_to(m, bits), 32);
	tyg_type_member(m, extra, "int", in, 40);
	tyg_type_record_complete(m, extra, 48, 8);

	p = begin("dbg_node", TYG_SYM_GLOBAL, sig(ty(TYG_I64), ty(TYG_I64), NULL, NULL, 0));
	tyg_val x = tyg_param(p, 0);
	tyg_local n = dvar(p, "node", node, 40, 8), nx = dvar(p, "other", node, 40, 8), c = dvar(p, "count", count, 8, 8);
	tyg_local bf = dvar(p, "bits", bits, 4, 4), pk = dvar(p, "pk", packed, 9, 1), ex = dvar(p, "extra", extra, 48, 8);
	tyg_store(p, tyg_at_local(ex, 0), k32(p, 1000));
	tyg_store(p, tyg_at_local(n, 0), x);
	tyg_store(p, tyg_at_local(n, 8), k32(p, 1));
	tyg_store(p, tyg_at_local(n, 12), k32(p, 2));
	for (int i = 0; i < 3; i++) tyg_store(p, tyg_at_local(n, 16 + 4 * i), tyg_bin(p, TYG_ADD, tyg_convert(p, TYG_TRUNC, TYG_I32, x), k32(p, 1 + i)));
	tyg_store(p, tyg_at_local(n, 28), k32(p, 2));
	tyg_store(p, tyg_at_local(n, 32), tyg_addr_of(p, tyg_at_local(nx, 0)));
	tyg_store(p, tyg_at_local(nx, 0), k64(p, 5));
	tyg_store(p, tyg_at_local(c, 0), k64(p, 3));
	tyg_store(p, tyg_at_local(bf, 0), k32(p, 0xab));
	tyg_store(p, tyg_at_local(pk, 0), tyg_iconst(p, TYG_I8, 1));
	tyg_store(p, tyg_at_local(pk, 1), tyg_bin(p, TYG_MUL, x, k64(p, 2)));
	r = ld64(p, n, 0);
	for (int off = 8; off < 32; off += 4) r = add(p, r, tyg_convert(p, TYG_SEXT, TYG_I64, tyg_load(p, TYG_I32, tyg_at_local(n, off))));
	r = add(p, r, tyg_load(p, TYG_I64, tyg_at_val(ld64(p, n, 32), 0)));
	r = add(p, r, ld64(p, c, 0));
	r = add(p, r, tyg_convert(p, TYG_ZEXT, TYG_I64, tyg_load(p, TYG_I32, tyg_at_local(bf, 0))));
	r = add(p, r, ld64(p, pk, 1));
	r = add(p, r, tyg_convert(p, TYG_SEXT, TYG_I64, tyg_load(p, TYG_I32, tyg_at_local(ex, 0))));
	tyg_ret(p, r);
	check(tyg_proc_end(p));
}

// Typed memory (tyg_at_type, tyg_at_field): struct Node { int32_t a; float f; unsigned char *ptr; int64_t b; }
// int64_t tg_t_node(struct Node *n, int32_t k) { r = n->a + n->b + (int64_t)n->f + n->ptr[0]; n->a += k; n->b *= k; n->f *= 2; n->ptr += 1; return r; }
// void tg_t_copy(struct Node *dst, const struct Node *src) { struct Node l = *src; l.b = -l.b; *dst = l; }
// union U { int32_t i; float f; int64_t l; }: int64_t tg_t_union(int64_t *u, int64_t v) { ((U *)u)->l = v; return ((U *)u)->i + (int64_t)((U *)u)->f * 2; }
// int64_t tg_t_misfit(struct Node *n): tags that do not fit the access are ignored: n->b read as an
// int32 tagged with b's type, n->f read as its bits tagged with f's, the sum
// struct Node tg_t_glob = {1, 0, NULL, 5}; int64_t tg_t_global(int32_t k) { tg_t_glob.a += k; return tg_t_glob.a + tg_t_glob.b; }
static void build_typed(void) {
	const tyg_type *ptr = tyg_type_ptr(m), *i32 = tyg_type_int(m, TYG_I32, 1), *i64 = tyg_type_int(m, TYG_I64, 1), *f32 = ty(TYG_F32);
	tyg_field nf[4] = {{NULL, 0}, {NULL, 4}, {NULL, 8}, {NULL, 16}};
	nf[0].type = i32; nf[1].type = f32; nf[2].type = ptr; nf[3].type = i64;
	const tyg_type *node = tyg_type_record(m, 24, 8, nf, 4);
	tyg_field uf[3] = {{NULL, 0}, {NULL, 0}, {NULL, 0}};
	uf[0].type = i32; uf[1].type = f32; uf[2].type = i64;
	const tyg_type *un = tyg_type_record(m, 8, 8, uf, 3);

	tyg_proc *p = begin("tg_t_node", TYG_SYM_GLOBAL, sig(i64, ptr, i32, NULL, 0));
	tyg_val n = tyg_param(p, 0), k = tyg_param(p, 1);
	tyg_val a = tyg_load(p, TYG_I32, tyg_at_field(tyg_at_val(n, 0), node, 0));
	tyg_val f = tyg_load(p, TYG_F32, tyg_at_field(tyg_at_val(n, 0), node, 1));
	tyg_val q = tyg_load(p, TYG_PTR, tyg_at_field(tyg_at_val(n, 0), node, 2));
	tyg_val b = tyg_load(p, TYG_I64, tyg_at_field(tyg_at_val(n, 0), node, 3));
	tyg_val r = tyg_bin(p, TYG_ADD, tyg_convert(p, TYG_SEXT, TYG_I64, a), b);
	r = tyg_bin(p, TYG_ADD, r, tyg_convert(p, TYG_FTOSI, TYG_I64, f));
	r = tyg_bin(p, TYG_ADD, r, tyg_convert(p, TYG_ZEXT, TYG_I64, tyg_load(p, TYG_I8, tyg_at_val(q, 0))));
	tyg_store(p, tyg_at_field(tyg_at_val(n, 0), node, 0), tyg_bin(p, TYG_ADD, a, k));
	tyg_store(p, tyg_at_field(tyg_at_val(n, 0), node, 3), tyg_bin(p, TYG_MUL, b, tyg_convert(p, TYG_SEXT, TYG_I64, k)));
	tyg_store(p, tyg_at_field(tyg_at_val(n, 0), node, 1), tyg_bin(p, TYG_FADD, f, f));
	tyg_store(p, tyg_at_field(tyg_at_val(n, 0), node, 2), tyg_ptr_add(p, q, k64(p, 1)));
	tyg_ret(p, r);
	check(tyg_proc_end(p));

	p = begin("tg_t_copy", TYG_SYM_GLOBAL, sig(ty(TYG_VOID), ptr, ptr, NULL, 0));
	tyg_local l = tyg_local_new(p, 24, 8);
	tyg_copy(p, tyg_at_type(tyg_at_local(l, 0), node), tyg_at_type(tyg_at_val(tyg_param(p, 1), 0), node), 24);
	tyg_val lb = tyg_load(p, TYG_I64, tyg_at_field(tyg_at_local(l, 0), node, 3));
	tyg_store(p, tyg_at_field(tyg_at_local(l, 0), node, 3), tyg_un(p, TYG_NEG, lb));
	tyg_copy(p, tyg_at_type(tyg_at_val(tyg_param(p, 0), 0), node), tyg_at_type(tyg_at_local(l, 0), node), 24);
	tyg_ret_void(p);
	check(tyg_proc_end(p));

	p = begin("tg_t_union", TYG_SYM_GLOBAL, sig(i64, ptr, i64, NULL, 0));
	tyg_val u = tyg_param(p, 0);
	tyg_store(p, tyg_at_field(tyg_at_val(u, 0), un, 2), tyg_param(p, 1));
	tyg_val ui = tyg_convert(p, TYG_SEXT, TYG_I64, tyg_load(p, TYG_I32, tyg_at_field(tyg_at_val(u, 0), un, 0)));
	tyg_val uf32 = tyg_convert(p, TYG_FTOSI, TYG_I64, tyg_load(p, TYG_F32, tyg_at_field(tyg_at_val(u, 0), un, 1)));
	tyg_ret(p, tyg_bin(p, TYG_ADD, ui, tyg_bin(p, TYG_MUL, uf32, k64(p, 2))));
	check(tyg_proc_end(p));

	p = begin("tg_t_before_store", TYG_SYM_GLOBAL, sig(i64, ptr, ptr, NULL, 0));
	tyg_val before = tyg_load(p, TYG_I64, tyg_at_type(tyg_at_val(tyg_param(p, 0), 0), i64));
	tyg_store(p, tyg_at_type(tyg_at_val(tyg_param(p, 1), 0), i64), k64(p, 42));
	tyg_ret(p, before);
	check(tyg_proc_end(p));

	p = begin("tg_t_local_borrows", TYG_SYM_GLOBAL, sig(i64, i64, ptr, NULL, 0));
	tyg_local src = tyg_local_typed(p, i64, 0), dst = tyg_local_typed(p, i64, 0), other = tyg_local_typed(p, i64, 0);
	tyg_local_set_aliasing(p, src, TYG_LOCAL_IMMUTABLE);
	tyg_local_set_aliasing(p, dst, TYG_LOCAL_CALL_BORROWED);
	tyg_store(p, tyg_at_local(src, 0), tyg_param(p, 0));
	tyg_store(p, tyg_at_local(dst, 0), k64(p, 0));
	tyg_callee inc = tyg_direct(tyg_symbol(m, "cc_increment_into", TYG_SYM_GLOBAL | TYG_SYM_FUNC));
	tyg_sig *inc_sig = sig(ty(TYG_VOID), ptr, ptr, NULL, 0);
	tyg_arg borrows[2];
	borrows[0] = tyg_arg_val(tyg_addr_of(p, tyg_at_local(src, 0)));
	borrows[1] = tyg_arg_val(tyg_addr_of(p, tyg_at_local(dst, 0)));
	tyg_call(p, inc_sig, inc, borrows, 2, NULL, NULL);
	tyg_val first = tyg_load(p, TYG_I64, tyg_at_local(dst, 0));
	tyg_store(p, tyg_at_val(tyg_param(p, 1), 0), first);
	borrows[1] = tyg_arg_val(tyg_addr_of(p, tyg_at_local(other, 0)));
	tyg_call(p, inc_sig, inc, borrows, 2, NULL, NULL);
	tyg_val second = tyg_load(p, TYG_I64, tyg_at_local(dst, 0));
	tyg_val initial = tyg_load(p, TYG_I64, tyg_at_local(src, 0));
	tyg_store(p, tyg_at_local(src, 0), k64(p, 100));
	tyg_call(p, inc_sig, inc, borrows, 2, NULL, NULL);
	tyg_val final = tyg_load(p, TYG_I64, tyg_at_local(src, 0));
	tyg_ret(p, add(p, add(p, first, second), add(p, initial, final)));
	check(tyg_proc_end(p));

	p = begin("tg_t_borrowed_store", TYG_SYM_GLOBAL, sig(i64, i64, NULL, NULL, 0));
	tyg_local pair = tyg_local_new(p, 16, 8);
	tyg_local_set_aliasing(p, pair, TYG_LOCAL_CALL_BORROWED);
	tyg_addr word = tyg_at_local(pair, 8);
	tyg_zero(p, tyg_at_local(pair, 0), 16);
	tyg_val old_word = tyg_load(p, TYG_I64, word);
	tyg_store(p, tyg_at_val(tyg_addr_of(p, word), 0), tyg_param(p, 0));
	tyg_ret(p, tyg_bin(p, TYG_XOR, old_word, tyg_load(p, TYG_I64, word)));
	check(tyg_proc_end(p));

	tyg_sig *reader = sig(i64, ptr, NULL, NULL, TYG_SIG_PURE);
	check(tyg_sig_read_only(reader, 0, 1));
	p = begin("tg_t_misfit", TYG_SYM_GLOBAL, reader);
	n = tyg_param(p, 0);
	tyg_val b32 = tyg_load(p, TYG_I32, tyg_at_field(tyg_at_val(n, 0), node, 3));
	tyg_val fbits = tyg_load(p, TYG_I32, tyg_at_field(tyg_at_val(n, 0), node, 1));
	tyg_ret(p, tyg_bin(p, TYG_ADD, tyg_convert(p, TYG_SEXT, TYG_I64, b32), tyg_convert(p, TYG_ZEXT, TYG_I64, fbits)));
	check(tyg_proc_end(p));

	// the global in a record of its own: struct { struct Node n; } tg_t_glob
	unsigned char image[24] = {0};
	int32_t one = 1;
	int64_t five = 5;
	memcpy(image, &one, 4);
	memcpy(image + 16, &five, 8);
	tyg_field wf = {NULL, 0};
	wf.type = node;
	const tyg_type *wrap = tyg_type_record(m, 24, 8, &wf, 1);
	tyg_sym glob = data("tg_t_glob", TYG_SYM_GLOBAL, TYG_SECTION_DATA, image, 24, 8);
	p = begin("tg_t_global", TYG_SYM_GLOBAL, sig(i64, i32, NULL, NULL, 0));
	tyg_addr gn = tyg_at_field(tyg_at_sym(glob, 0), wrap, 0);
	tyg_val ga = tyg_bin(p, TYG_ADD, tyg_load(p, TYG_I32, tyg_at_field(gn, node, 0)), tyg_param(p, 0));
	tyg_store(p, tyg_at_field(gn, node, 0), ga);
	tyg_ret(p, tyg_bin(p, TYG_ADD, tyg_convert(p, TYG_SEXT, TYG_I64, ga), tyg_load(p, TYG_I64, tyg_at_field(gn, node, 3))));
	check(tyg_proc_end(p));

	// struct Outer { int32_t k; struct Node n; struct Node arr[2]; }: int64_t tg_t_path(struct Outer *o, int64_t i)
	// { o->n.b += o->k; o->arr[i].f = o->arr[1 - i].f * 2; o->arr[0] = o->n; return o->n.b + (int64_t)o->arr[i].f; }
	// every access a path from Outer; the second index through tyg_at_type on a moved address
	tyg_field of[3] = {{NULL, 0}, {NULL, 8}, {NULL, 32}};
	of[0].type = i32; of[1].type = node; of[2].type = tyg_type_array(m, node, 2);
	const tyg_type *outer = tyg_type_record(m, 80, 8, of, 3);
	p = begin("tg_t_path", TYG_SYM_GLOBAL, sig(i64, ptr, i64, NULL, 0));
	tyg_addr o = tyg_at_type(tyg_at_val(tyg_param(p, 0), 0), outer);
	tyg_val oi = tyg_param(p, 1);
	tyg_addr nb = tyg_at_field(tyg_at_field(o, outer, 1), node, 3);
	tyg_val okv = tyg_convert(p, TYG_SEXT, TYG_I64, tyg_load(p, TYG_I32, tyg_at_field(o, outer, 0)));
	tyg_store(p, nb, tyg_bin(p, TYG_ADD, tyg_load(p, TYG_I64, nb), okv));
	tyg_addr arr = tyg_at_field(o, outer, 2);
	tyg_val ei = tyg_ptr_add(p, tyg_param(p, 0), tyg_bin(p, TYG_MUL, oi, k64(p, 24)));
	tyg_val ej = tyg_ptr_add(p, tyg_param(p, 0), tyg_bin(p, TYG_MUL, tyg_bin(p, TYG_SUB, k64(p, 1), oi), k64(p, 24)));
	tyg_addr fi = tyg_at_field(tyg_at_type(tyg_at_val(ei, 32), node), node, 1);
	tyg_addr fj = tyg_at_field(tyg_at_type(tyg_at_val(ej, 32), node), node, 1);
	tyg_val fv = tyg_load(p, TYG_F32, fj);
	tyg_store(p, fi, tyg_bin(p, TYG_FADD, fv, fv));
	tyg_copy(p, tyg_at_elem(arr, of[2].type, 0), tyg_at_field(o, outer, 1), 24);
	tyg_val fr = tyg_convert(p, TYG_FTOSI, TYG_I64, tyg_load(p, TYG_F32, fi));
	tyg_ret(p, tyg_bin(p, TYG_ADD, tyg_load(p, TYG_I64, nb), fr));
	check(tyg_proc_end(p));
}

// Step 7: symbols the header text declares (TYG_SYM_DECLARED). With C output the text is
// printed after the prelude and no prototype or extern is, with an object it is ignored and
// they are plain externs; cgen_main.c defines host_twice, host_mix, host_counter and host_inl
// (the C's host_inl is the header's static inline, the object's is cgen_main.c's).
//   int64_t hd_twice_inc(int64_t x)        { return host_twice(x) + 1; }
//   double  hd_mix(void *p, double d)      { return host_mix(p, d); }
//   int64_t hd_counter_add(int64_t n)      { host_counter += n; return host_counter; }
//   void   *hd_counter_addr(void)          { return &host_counter; }
//   int64_t hd_inline(int64_t x)           { return host_inl(x) + host_twice(x); }
static void build_host(void) {
	const tyg_type *i64 = ty(TYG_I64), *f64 = ty(TYG_F64), *ptr = tyg_type_ptr(m);
	tyg_c_header(m, "#include <stdint.h>");
	tyg_c_header(m, "int64_t host_twice(int64_t); double host_mix(void *p, double d);\n"
	                "static inline int64_t host_inl(int64_t x) { return x * 3; }");
	tyg_c_header(m, "extern int64_t host_counter;");
	unsigned decl = TYG_SYM_DECLARED | TYG_SYM_GLOBAL;
	tyg_sym twice = tyg_symbol(m, "host_twice", TYG_SYM_FUNC | decl);
	tyg_sym mix = tyg_symbol(m, "host_mix", TYG_SYM_FUNC | decl);
	tyg_sym inl = tyg_symbol(m, "host_inl", TYG_SYM_FUNC | decl);
	tyg_sym counter = tyg_symbol(m, "host_counter", decl);
	check(twice < 0 || mix < 0 || inl < 0 || counter < 0);
	tyg_sig *s_ii = sig(i64, i64, NULL, NULL, 0);
	tyg_proc *p = begin("hd_twice_inc", TYG_SYM_GLOBAL, s_ii);
	tyg_arg a = V(tyg_param(p, 0));
	tyg_ret(p, tyg_bin(p, TYG_ADD, tyg_call(p, s_ii, tyg_direct(twice), &a, 1, NULL, NULL), k64(p, 1)));
	check(tyg_proc_end(p));
	p = begin("hd_mix", TYG_SYM_GLOBAL, sig(f64, ptr, f64, NULL, 0));
	tyg_arg as[2] = {V(tyg_param(p, 0)), V(tyg_param(p, 1))};
	tyg_ret(p, tyg_call(p, sig(f64, ptr, f64, NULL, 0), tyg_direct(mix), as, 2, NULL, NULL));
	check(tyg_proc_end(p));
	p = begin("hd_counter_add", TYG_SYM_GLOBAL, s_ii);
	tyg_val c = tyg_load(p, TYG_I64, tyg_at_sym(counter, 0));
	tyg_store(p, tyg_at_sym(counter, 0), tyg_bin(p, TYG_ADD, c, tyg_param(p, 0)));
	tyg_ret(p, tyg_load(p, TYG_I64, tyg_at_sym(counter, 0)));
	check(tyg_proc_end(p));
	p = begin("hd_counter_addr", TYG_SYM_GLOBAL, sig(ptr, NULL, NULL, NULL, 0));
	tyg_ret(p, tyg_addr_of(p, tyg_at_sym(counter, 0)));
	check(tyg_proc_end(p));
	p = begin("hd_inline", TYG_SYM_GLOBAL, s_ii);
	a = V(tyg_param(p, 0));
	tyg_val r1 = tyg_call(p, s_ii, tyg_direct(inl), &a, 1, NULL, NULL);
	tyg_val r2 = tyg_call(p, s_ii, tyg_direct(twice), &a, 1, NULL, NULL);
	tyg_ret(p, tyg_bin(p, TYG_ADD, r1, r2));
	check(tyg_proc_end(p));
}

// The errors of TYG_SYM_DECLARED, in a module of their own; object output ignores the flag.
static void check_declared_errors(tyg_target t) {
	tyg_module *e = tyg_module_new(t, "declared.tg");
	static const char *const bad[] = {"has.dot", "memcpy", "while", "tyg_x", "sqrtf", "1abc", "v12"};
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		tyg_sym s = tyg_symbol(e, bad[i], TYG_SYM_FUNC | TYG_SYM_DECLARED);
		if (t.output == TYG_OUTPUT_C ? (s != TYG_NO_SYM || tyg_error(e) == NULL || strstr(tyg_error(e), "TYG_SYM_DECLARED") == NULL) : s < 0) {
			fprintf(stderr, "cgen.c: DECLARED %s: %s\n", bad[i], tyg_error(e) ? tyg_error(e) : "no error");
			exit(1);
		}
	}
	tyg_module_free(e);
	if (t.output != TYG_OUTPUT_C) return;
	e = tyg_module_new(t, "declared.tg");
	tyg_sym f = tyg_symbol(e, "host_f", TYG_SYM_FUNC | TYG_SYM_DECLARED);
	tyg_sym d = tyg_symbol(e, "host_d", TYG_SYM_DECLARED);
	tyg_sym late = tyg_symbol(e, "host_late", TYG_SYM_FUNC);
	tyg_symbol_add_flags(e, late, TYG_SYM_DECLARED);
	const tyg_type *v = tyg_type_scalar(e, TYG_VOID);
	tyg_sig *s = tyg_sig_new(e, v, NULL, 0, 0);
	if (tyg_proc_begin(e, f, s) != NULL || strstr(tyg_error(e), "declared by the header, not defined here") == NULL ||
	    tyg_proc_begin(e, late, s) != NULL || strstr(tyg_error(e), "declared by the header, not defined here") == NULL ||
	    tyg_data(e, d, TYG_SECTION_BSS, NULL, 8, 8) == 0 || strstr(tyg_error(e), "declared by the header, not defined here") == NULL) {
		fprintf(stderr, "cgen.c: defining a DECLARED symbol did not fail: %s\n", tyg_error(e) ? tyg_error(e) : "no error");
		exit(1);
	}
	tyg_module_free(e);
}

// Regressions for C expression folding (10-char RHS, compound 0x..u ternary, _Bool forwarding,
// volatile ordering/folding) and forward call with differing definition signature.
static void build_regressions(void) {
	const tyg_type *i8 = ty(TYG_I8), *i32 = ty(TYG_I32), *i64 = ty(TYG_I64), *ptr = tyg_type_ptr(m);
	const tyg_type *dt_u8 = tyg_type_base(m, "u8", TYG_DT_UNSIGNED, 1);
	const tyg_type *dt_bool = tyg_type_base(m, "bool", TYG_DT_BOOL, 1);

	// 1. Named 1-letter u8 local x: `(uint8_t)x` is 10 chars; must not be treated as a constant
	//    and hoisted past `x = 99`.
	tyg_proc *p = begin("tg_fold_10char", TYG_SYM_GLOBAL, sig(i32, i8, NULL, NULL, 0));
	tyg_local lx = tyg_local_new(p, 1, 1);
	tyg_debug_var(p, "x", dt_u8, tyg_at_local(lx, 0), file, 1);
	tyg_store(p, tyg_at_local(lx, 0), tyg_param(p, 0));
	tyg_val snap = tyg_load(p, TYG_I8, tyg_at_local(lx, 0));
	tyg_store(p, tyg_at_local(lx, 0), tyg_iconst(p, TYG_I8, 99));
	tyg_val after = tyg_load(p, TYG_I8, tyg_at_local(lx, 0));
	tyg_val sum = tyg_bin(p, TYG_ADD, tyg_convert(p, TYG_ZEXT, TYG_I32, snap), tyg_convert(p, TYG_ZEXT, TYG_I32, after));
	tyg_ret(p, sum);
	check(tyg_proc_end(p));

	// 2. Select whose condition and false arm fold to hex constants: `0x1u ? v : 0x2u` must not
	//    be misclassified as a constant (unparenthesized) when added to p1.
	p = begin("tg_fold_ternary", TYG_SYM_GLOBAL, sig(i32, i32, i32, NULL, 0));
	tyg_val sel = tyg_select(p, tyg_iconst(p, TYG_I8, 1), tyg_param(p, 0), k32(p, 2));
	tyg_ret(p, tyg_bin(p, TYG_ADD, sel, tyg_param(p, 1)));
	check(tyg_proc_end(p));

	// 3. Named _Bool local: storing an i8 > 1 into _Bool must not clamp later uses of the vreg.
	p = begin("tg_fold_bool_var", TYG_SYM_GLOBAL, sig(i32, i8, NULL, NULL, 0));
	tyg_local lb = tyg_local_new(p, 1, 1);
	tyg_debug_var(p, "b", dt_bool, tyg_at_local(lb, 0), file, 2);
	tyg_val pv = tyg_param(p, 0);
	tyg_store(p, tyg_at_local(lb, 0), pv);
	tyg_val plus1 = tyg_bin(p, TYG_ADD, pv, tyg_iconst(p, TYG_I8, 1));
	tyg_ret(p, tyg_convert(p, TYG_ZEXT, TYG_I32, plus1));
	check(tyg_proc_end(p));

	// 4. Volatile load used only in a Select arm must still execute before Select.
	p = begin("tg_fold_vol_sel", TYG_SYM_GLOBAL, sig(i32, ptr, i8, NULL, 0));
	tyg_val vl = tyg_load_volatile(p, TYG_I32, tyg_at_val(tyg_param(p, 0), 0));
	tyg_ret(p, tyg_select(p, tyg_param(p, 1), vl, k32(p, 7)));
	check(tyg_proc_end(p));

	// 5. Forward call with one signature to a procedure defined later with a different signature
	//    (int64_t vs void *): C output must cast the forward call cleanly.
	tyg_sym late_fn = tyg_symbol(m, "tg_late_sig_def", TYG_SYM_FUNC | TYG_SYM_GLOBAL);
	p = begin("tg_late_sig_call", TYG_SYM_GLOBAL, sig(i64, i64, NULL, NULL, 0));
	tyg_arg la = V(tyg_param(p, 0));
	tyg_ret(p, tyg_call(p, sig(i64, i64, NULL, NULL, 0), tyg_direct(late_fn), &la, 1, NULL, NULL));
	check(tyg_proc_end(p));
	p = tyg_proc_begin(m, late_fn, sig(i64, ptr, NULL, NULL, 0));
	tyg_ret(p, tyg_bin(p, TYG_ADD, tyg_param(p, 0), k64(p, 11)));
	check(tyg_proc_end(p));
}

// API validation, error paths and edge cases that must fail cleanly without crashing or looping.
static void check_api_errors(tyg_target t) {
	// tyg_switch: negative n and failed branch_table must not write out of bounds
	{
		tyg_module *e = tyg_module_new(t, "err_sw.tg");
		const tyg_type *i32 = tyg_type_scalar(e, TYG_I32);
		tyg_sig *s = tyg_sig_new(e, i32, &i32, 1, 0);
		tyg_proc *p = tyg_proc_begin(e, tyg_symbol(e, "sw_neg", TYG_SYM_FUNC | TYG_SYM_GLOBAL), s);
		int cs[1] = {0};
		tyg_switch(p, tyg_param(p, 0), -5, NULL, cs, 1);
		if (tyg_proc_end(p) == 0) { fprintf(stderr, "cgen.c: tyg_switch(n < 0) should fail\n"); exit(1); }
		p = tyg_proc_begin(e, tyg_symbol(e, "sw_bad", TYG_SYM_FUNC | TYG_SYM_GLOBAL), s);
		int64_t vals[1] = {1};
		tyg_switch(p, 99999, 1, vals, cs, 1);
		if (tyg_proc_end(p) == 0) { fprintf(stderr, "cgen.c: tyg_switch(bad v) should fail\n"); exit(1); }
		tyg_module_free(e);
	}
	// tyg_type_name: arm64 macOS TYG_F80 (static const), C keyword, and >260-char colliding names
	{
		tyg_target mt = t;
		mt.arch = TYG_ARCH_ARM64;
		mt.os = TYG_OS_DARWIN;
		tyg_module *e = tyg_module_new(mt, "err_tname.tg");
		if (tyg_type_name(e, tyg_type_scalar(e, TYG_F80), "MyLD", NULL) == 0) {
			fprintf(stderr, "cgen.c: tyg_type_name on apple f80 should fail\n");
			exit(1);
		}
		tyg_field f = {tyg_type_scalar(e, TYG_I32), 0};
		const tyg_type *r1 = tyg_type_record(e, 4, 4, &f, 1);
		const tyg_type *r2 = tyg_type_record(e, 4, 4, &f, 1);
		if (tyg_type_name(e, r1, "struct", NULL) == 0) {
			fprintf(stderr, "cgen.c: tyg_type_name on C keyword should fail\n");
			exit(1);
		}
		char long_name[280];
		memset(long_name, 'a', 270);
		long_name[270] = 0;
		if (tyg_type_name(e, r1, long_name, NULL) != 0 || tyg_type_name(e, r2, long_name, NULL) != 0) {
			fprintf(stderr, "cgen.c: tyg_type_name on long colliding names failed: %s\n", tyg_error(e));
			exit(1);
		}
		tyg_module_free(e);
	}
	// tyg_data_reloc on function symbol & offset overflow; double-def alias/common; DECLARED on defined; NULL path; empty header
	{
		tyg_target lt = t;
		lt.os = TYG_OS_LINUX;
		lt.arch = TYG_ARCH_X64;
		tyg_module *e = tyg_module_new(lt, "err_api.tg");
		tyg_c_header(e, "");
		if (tyg_module_write(e, NULL) == 0) { fprintf(stderr, "cgen.c: tyg_module_write(NULL) should fail\n"); exit(1); }
		const tyg_type *vt = tyg_type_scalar(e, TYG_VOID);
		tyg_sig *vs = tyg_sig_new(e, vt, NULL, 0, 0);
		tyg_sym fn = tyg_symbol(e, "fn_rel", TYG_SYM_FUNC | TYG_SYM_GLOBAL);
		tyg_proc *p = tyg_proc_begin(e, fn, vs);
		tyg_ret_void(p);
		if (tyg_proc_end(p) != 0) { fprintf(stderr, "cgen.c: fn_rel failed\n"); exit(1); }
		if (tyg_data_reloc(e, fn, 0, 8, fn, 0) == 0) { fprintf(stderr, "cgen.c: tyg_data_reloc on func should fail\n"); exit(1); }
		uint64_t zero = 0;
		tyg_sym d = tyg_symbol(e, "dat_rel", TYG_SYM_GLOBAL);
		if (tyg_data(e, d, TYG_SECTION_DATA, &zero, 8, 8) != 0) { fprintf(stderr, "cgen.c: dat_rel failed\n"); exit(1); }
		if (tyg_data_reloc(e, d, INT64_MAX - 2, 8, fn, 0) == 0) { fprintf(stderr, "cgen.c: tyg_data_reloc overflow should fail\n"); exit(1); }
		tyg_sym al = tyg_symbol(e, "dat_alias", TYG_SYM_GLOBAL);
		if (tyg_alias(e, al, d) != 0) { fprintf(stderr, "cgen.c: alias failed: %s\n", tyg_error(e)); exit(1); }
		if (tyg_data(e, al, TYG_SECTION_DATA, &zero, 8, 8) == 0) { fprintf(stderr, "cgen.c: double-def alias via tyg_data should fail\n"); exit(1); }
		tyg_sym cm = tyg_symbol(e, "dat_common", TYG_SYM_GLOBAL);
		if (tyg_common(e, cm, 8, 8) != 0) { fprintf(stderr, "cgen.c: common failed\n"); exit(1); }
		if (tyg_data(e, cm, TYG_SECTION_BSS, NULL, 8, 8) == 0) { fprintf(stderr, "cgen.c: double-def common via tyg_data should fail\n"); exit(1); }
		if (tyg_type_array(e, tyg_type_base(e, "i64", 8, TYG_DT_SIGNED), INT64_MAX) != NULL) {
			fprintf(stderr, "cgen.c: tyg_type_array overflow should fail\n");
			exit(1);
		}
		// TYG_VOID in vararg and va_arg must fail
		const tyg_type *i32 = tyg_type_scalar(e, TYG_I32);
		tyg_sig *vas = tyg_sig_new(e, vt, &i32, 1, TYG_SIG_VARIADIC);
		p = tyg_proc_begin(e, tyg_symbol(e, "va_bad", TYG_SYM_FUNC | TYG_SYM_GLOBAL), vas);
		tyg_arg va_args[2] = {V(tyg_param(p, 0)), V(tyg_param(p, 0))};
		const tyg_type *vt_arr[1] = {vt};
		tyg_call(p, vas, tyg_direct(fn), va_args, 2, vt_arr, NULL);
		if (tyg_proc_end(p) == 0) { fprintf(stderr, "cgen.c: void vararg should fail\n"); exit(1); }
		tyg_module_free(e);
	}
	// arm64 named exec section with 1-byte data + proc (previously infinite-looped)
	{
		tyg_target a64 = {TYG_ARCH_ARM64, TYG_OS_LINUX, 1, TYG_DEBUG_NONE, TYG_OUTPUT_OBJECT, 0, TYG_OPT_DEFAULT};
		tyg_module *e = tyg_module_new(a64, "err_a64_exec.tg");
		uint8_t b = 0x42;
		tyg_sym d = tyg_symbol(e, "odd_exec_data", TYG_SYM_GLOBAL);
		if (tyg_data_named(e, d, ".odd_exec", TYG_SECF_EXEC, &b, 1, 1) != 0) { fprintf(stderr, "cgen.c: odd_exec_data failed\n"); exit(1); }
		tyg_sig *vs = tyg_sig_new(e, tyg_type_scalar(e, TYG_VOID), NULL, 0, 0);
		tyg_proc *p = tyg_proc_begin(e, tyg_symbol(e, "odd_exec_fn", TYG_SYM_FUNC | TYG_SYM_GLOBAL), vs);
		if (tyg_proc_section(p, ".odd_exec") != 0) { fprintf(stderr, "cgen.c: tyg_proc_section failed\n"); exit(1); }
		tyg_ret_void(p);
		if (tyg_proc_end(p) != 0) { fprintf(stderr, "cgen.c: odd_exec_fn failed\n"); exit(1); }
		const uint8_t *bytes; size_t size;
		if (tyg_module_emit(e, &bytes, &size) != 0) { fprintf(stderr, "cgen.c: emit odd_exec failed\n"); exit(1); }
		tyg_module_free(e);
	}
	// COFF 0-byte data symbol must emit cleanly in its own section
	{
		tyg_target wt = {TYG_ARCH_X64, TYG_OS_WINDOWS, 1, TYG_DEBUG_DEFAULT, TYG_OUTPUT_OBJECT, 0, TYG_OPT_DEFAULT};
		tyg_module *e = tyg_module_new(wt, "err_coff_zero.tg");
		tyg_sym z = tyg_symbol(e, "zero_sym", TYG_SYM_GLOBAL);
		if (tyg_data(e, z, TYG_SECTION_RODATA, NULL, 0, 1) != 0) { fprintf(stderr, "cgen.c: zero_sym failed\n"); exit(1); }
		const uint8_t *bytes; size_t size;
		if (tyg_module_emit(e, &bytes, &size) != 0) { fprintf(stderr, "cgen.c: emit coff zero_sym failed\n"); exit(1); }
		tyg_module_free(e);
	}
}

// A foreign symbol the C renames (sqrt, sin: math.h names) gets the same C name in every
// module, whatever its index: MSVC binds the C name to the real one program-wide.
static void check_stable_names(tyg_target t) {
	if (t.output != TYG_OUTPUT_C) return;
	static const char *const names[] = {"sqrt", "sin"};
	for (int order = 0; order < 2; order++) {
		tyg_module *e = tyg_module_new(t, "names.tg");
		for (int i = 0; i < 2; i++) tyg_symbol(e, names[(i + order) % 2], TYG_SYM_FUNC | TYG_SYM_GLOBAL | TYG_SYM_FOREIGN);
		const uint8_t *bytes;
		size_t size;
		if (tyg_module_emit(e, &bytes, &size) != 0) { fprintf(stderr, "cgen.c: emit names.tg: %s\n", tyg_error(e)); exit(1); }
		char *c = malloc(size + 1);
		memcpy(c, bytes, size);
		c[size] = 0;
		if (strstr(c, "TYG_ALTERNATE_NAME(tyg_s_sqrt, \"sqrt\")") == NULL || strstr(c, "TYG_ALTERNATE_NAME(tyg_s_sin, \"sin\")") == NULL) {
			fprintf(stderr, "cgen.c: the C names of sqrt and sin depend on their order\n");
			exit(1);
		}
		free(c);
		tyg_module_free(e);
	}
	// v0.2 API: portable C target (TYG_ARCH_ANY / TYG_OS_ANY), Windows ARM64 C output,
	// tyg_error_clear, tyg_symbol_local, structured data builder, unified record type,
	// zero-size typed local, tyg_null, tyg_at_index, tyg_proc_dump, verify_ir.
	{
		tyg_target ct = tyg_c_target();
		ct.verify_ir = 1;
		tyg_module *e = tyg_module_new(ct, "v02.c");
		if (!e) { fprintf(stderr, "v02: tyg_c_target failed\n"); exit(1); }
		if (tyg_module_language(e, TYG_LANG_ZIG) != 0) { fprintf(stderr, "v02: language failed\n"); exit(1); }
		if (tyg_module_language(e, 0) == 0 || !tyg_error(e)) { fprintf(stderr, "v02: bad language should fail\n"); exit(1); }
		tyg_error_clear(e);
		if (tyg_error(e) != NULL) { fprintf(stderr, "v02: tyg_error_clear failed\n"); exit(1); }
		tyg_sym l1 = tyg_symbol_local(e, "str", 0);
		tyg_sym l2 = tyg_symbol_local(e, "str", 0);
		if (l1 == TYG_NO_SYM || l2 == TYG_NO_SYM || l1 == l2) { fprintf(stderr, "v02: tyg_symbol_local failed\n"); exit(1); }
		if (tyg_data(e, l1, TYG_SECTION_RODATA, "hi", 3, 1) != 0) { fprintf(stderr, "v02: data failed\n"); exit(1); }
		if (tyg_data_begin(e, l2, TYG_SECTION_DATA, 8) != 0) { fprintf(stderr, "v02: data_begin failed\n"); exit(1); }
		tyg_data_ptr(e, l1, 1);
		tyg_data_zero(e, 4);
		tyg_data_bytes(e, "abcd", 4);
		if (tyg_data_end(e) != 0) { fprintf(stderr, "v02: data_end failed\n"); exit(1); }
		tyg_type *rec = tyg_type_record_begin(e, TYG_DT_STRUCT, "V02Pair", 0, 0);
		tyg_type_member(e, rec, "a", tyg_type_scalar(e, TYG_I64), 0);
		tyg_type_member(e, rec, "b", tyg_type_scalar(e, TYG_I64), 8);
		tyg_type_record_complete(e, rec, 16, 8);
		const tyg_type *zst = tyg_type_record(e, 0, 1, NULL, 0);
		const tyg_type *arr = tyg_type_array(e, tyg_type_scalar(e, TYG_I64), 4);
		const tyg_type *ps[2] = {rec, tyg_type_scalar(e, TYG_I64)};
		tyg_sig *sg = tyg_sig_new(e, tyg_type_scalar(e, TYG_PTR), ps, 2, 0);
		tyg_proc *p = tyg_proc_begin(e, tyg_symbol(e, "v02_fn", TYG_SYM_FUNC | TYG_SYM_GLOBAL), sg);
		tyg_local zl = tyg_local_typed(p, zst, 0); (void)zl;
		tyg_local al = tyg_local_typed(p, arr, 0);
		tyg_addr el = tyg_at_index(p, tyg_at_local(al, 0), arr, tyg_param(p, 1));
		tyg_store(p, el, tyg_load(p, TYG_I64, tyg_at_val(tyg_param(p, 0), 0)));
		tyg_debug_param(p, "pair", rec, tyg_at_val(tyg_param(p, 0), 0), 0, 0);
		tyg_ret(p, tyg_null(p));
		const char *ir = tyg_proc_dump(p);
		if (!ir || strstr(ir, "v02_fn") == NULL) { fprintf(stderr, "v02: tyg_proc_dump failed\n"); exit(1); }
		if (tyg_proc_end(p) != 0) { fprintf(stderr, "v02: proc_end failed: %s\n", tyg_error(e)); exit(1); }
		const uint8_t *bytes = NULL; size_t sz = 0;
		if (tyg_module_emit(e, &bytes, &sz) != 0 || sz == 0) { fprintf(stderr, "v02: emit failed\n"); exit(1); }
		if (strstr((const char *)bytes, "#define TYG_TARGET_X64") != NULL) { fprintf(stderr, "v02: portable C should not define TYG_TARGET_X64\n"); exit(1); }
		tyg_module_free(e);
		// Windows ARM64 C output is now allowed
		tyg_target wa = {TYG_ARCH_ARM64, TYG_OS_WINDOWS, 0, TYG_DEBUG_NONE, TYG_OUTPUT_C, 0, TYG_OPT_DEFAULT};
		e = tyg_module_new(wa, "wa.c");
		if (!e) { fprintf(stderr, "v02: windows-arm64 C target should succeed\n"); exit(1); }
		tyg_module_free(e);
	}
}

static void check_va_layout(void) {
	static const struct { tyg_arch arch; tyg_os os; int size; } cases[] = {
		{TYG_ARCH_ANY, TYG_OS_ANY, 32},
		{TYG_ARCH_X64, TYG_OS_ANY, 32}, {TYG_ARCH_ARM64, TYG_OS_ANY, 32},
		{TYG_ARCH_ANY, TYG_OS_LINUX, 32}, {TYG_ARCH_ANY, TYG_OS_DARWIN, 32}, {TYG_ARCH_ANY, TYG_OS_WINDOWS, 32},
		{TYG_ARCH_X64, TYG_OS_LINUX, 24}, {TYG_ARCH_X64, TYG_OS_DARWIN, 24}, {TYG_ARCH_X64, TYG_OS_WINDOWS, 8},
		{TYG_ARCH_ARM64, TYG_OS_LINUX, 32}, {TYG_ARCH_ARM64, TYG_OS_DARWIN, 8}, {TYG_ARCH_ARM64, TYG_OS_WINDOWS, 8},
	};
	if (tyg_va_list_size(NULL) != 8 || tyg_va_list_align(NULL) != 8) {
		fprintf(stderr, "cgen.c: wrong NULL va_list layout\n");
		exit(1);
	}
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		tyg_target t = tyg_c_target();
		t.arch = cases[i].arch;
		t.os = cases[i].os;
		tyg_module *e = tyg_module_new(t, "layout.tg");
		if (!e || tyg_va_list_size(e) != cases[i].size || tyg_va_list_align(e) != 8) {
			fprintf(stderr, "cgen.c: wrong va_list layout for arch %d os %d\n", t.arch, t.os);
			exit(1);
		}
		tyg_module_free(e);
	}
}

// A variadic signature alone needs no guard. Helpers can take a va_list by address.
static void check_va_guard(void) {
	enum { none, start, arg, copy, rejected };
	static const struct { int op; tyg_arch arch; tyg_os os; int size; } cases[] = {
		{none, TYG_ARCH_ANY, TYG_OS_ANY, 0},
		{start, TYG_ARCH_ANY, TYG_OS_ANY, 32},
		{arg, TYG_ARCH_X64, TYG_OS_LINUX, 24},
		{copy, TYG_ARCH_X64, TYG_OS_WINDOWS, 8},
		{rejected, TYG_ARCH_ANY, TYG_OS_ANY, 0},
	};
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		int op = cases[i].op;
		tyg_target t = tyg_c_target();
		t.arch = cases[i].arch;
		t.os = cases[i].os;
		tyg_module *e = tyg_module_new(t, "guard.tg");
		if (!e) {
			fprintf(stderr, "cgen.c: no module for guard.tg\n");
			exit(1);
		}
		const tyg_type *ptr = tyg_type_ptr(e), *params[] = {ptr, ptr};
		const tyg_type *i32 = tyg_type_scalar(e, TYG_I32);
		tyg_sig *s = tyg_sig_new(e, i32, params, 2, op == none || op == start ? TYG_SIG_VARIADIC : 0);
		tyg_proc *p = tyg_proc_begin(e, tyg_symbol(e, "guard", TYG_SYM_GLOBAL | TYG_SYM_FUNC), s);
		if (!p) {
			const char *err = tyg_error(e);
			fprintf(stderr, "cgen.c: begin guard.tg: %s\n", err ? err : "no error");
			exit(1);
		}
		tyg_val ap = tyg_param(p, 0);
		if (op == start) tyg_va_start(p, ap);
		if (op == copy || op == rejected) tyg_va_copy(p, ap, tyg_param(p, 1));
		// Fail in the C emitter after it sees the va_copy.
		if (op == rejected) tyg_intrin(p, TYG_STACK_RESTORE, tyg_intrin(p, TYG_STACK_POINTER, 0));
		if (op == arg) tyg_ret(p, tyg_load(p, TYG_I32, tyg_at_val(tyg_va_arg(p, ap, i32), 0)));
		else tyg_ret(p, k32(p, 0));
		int status = tyg_proc_end(p);
		const char *err = tyg_error(e);
		if (op == rejected) {
			if (!status || !err || !strstr(err, "C output: stack save and restore are not supported")) {
				fprintf(stderr, "cgen.c: expected C emitter to reject guard.tg: %s\n", err ? err : "no error");
				exit(1);
			}
			tyg_error_clear(e);
		} else if (status) {
			fprintf(stderr, "cgen.c: end guard.tg: %s\n", err ? err : "no error");
			exit(1);
		}
		const uint8_t *bytes;
		size_t size;
		if (tyg_module_emit(e, &bytes, &size)) {
			err = tyg_error(e);
			fprintf(stderr, "cgen.c: emit guard.tg: %s\n", err ? err : "no error");
			exit(1);
		}
		char *c = malloc(size + 1);
		if (!c) {
			fprintf(stderr, "cgen.c: no memory for emitted guard.tg\n");
			exit(1);
		}
		memcpy(c, bytes, size);
		c[size] = 0;
		char bound[80];
		snprintf(bound, sizeof(bound), "typedef char tyg_va_size[sizeof(va_list) <= %d ? 1 : -1];\n", cases[i].size);
		if (cases[i].size == 0 ? strstr(c, "sizeof(va_list)") || strstr(c, "struct tyg_va_probe")
		                       : !strstr(c, bound) || !strstr(c, "typedef char tyg_va_align[offsetof(struct tyg_va_probe, ap) <= 8 ? 1 : -1];\n")) {
			fprintf(stderr, "cgen.c: wrong va_list guard for operation %d\n", op);
			exit(1);
		}
		free(c);
		tyg_module_free(e);
	}
}

int main(int argc, char **argv) {
	char const *out = argc > 1 ? argv[1] : "cgen-c.c";
	char const *target = argc > 2 ? argv[2] : "c";
	static const struct { const char *name; tyg_arch arch; tyg_os os; } targets[] = {
		{"linux-x64", TYG_ARCH_X64, TYG_OS_LINUX}, {"linux-arm64", TYG_ARCH_ARM64, TYG_OS_LINUX},
		{"macos-arm64", TYG_ARCH_ARM64, TYG_OS_DARWIN}, {"macos-x64", TYG_ARCH_X64, TYG_OS_DARWIN},
		{"windows", TYG_ARCH_X64, TYG_OS_WINDOWS},
	};
	tyg_target t = tyg_host_target();
	t.output = TYG_OUTPUT_C;
	if (strcmp(target, "c") != 0) {
		// c-<target>: C for that target, which run.sh compiles for x86-64 under Rosetta
		int c_for = strncmp(target, "c-", 2) == 0;
		size_t i = 0;
		while (i < sizeof(targets) / sizeof(targets[0]) && strcmp(target + 2 * c_for, targets[i].name) != 0) i++;
		if (i == sizeof(targets) / sizeof(targets[0])) {
			fprintf(stderr, "usage: cgen out [c|linux-x64|linux-arm64|macos-arm64|macos-x64|windows|c-<target>] [fast|o2|o3]\n");
			return 2;
		}
		t.arch = targets[i].arch;
		t.os = targets[i].os;
		t.pic = 1;
		t.debug_info = TYG_DEBUG_DEFAULT;
		t.output = c_for ? TYG_OUTPUT_C : TYG_OUTPUT_OBJECT;
	}
	for (int i = 3; i < argc; i++) { // run.sh: the host's object once more
		if (strcmp(argv[i], "fast") == 0) t.opt = TYG_OPT_FAST;
		if (strcmp(argv[i], "o2") == 0) t.opt = TYG_OPT_O2;
		if (strcmp(argv[i], "o3") == 0) t.opt = TYG_OPT_O3;
	}
	module_target = t;
	m = tyg_module_new(t, "cgen.tg");
	if (!m) { fprintf(stderr, "no module\n"); return 1; }
	file = tyg_debug_file(m, "cgen.tg");
	build_ops();
	build_select();
	build_memory();
	build_pointers();
	build_typed();
	build_misc();
	build_data();
	build_calls();
	build_varargs();
	build_structs();
	build_setjmp();
	build_atomics();
	build_intrinsics(t.output == TYG_OUTPUT_C);
	build_alloca();
	build_debug();
	build_host();
	build_regressions();
	check_declared_errors(t);
	check_api_errors(t);
	check_stable_names(t);
	if (t.output == TYG_OUTPUT_C) {
		check_va_layout();
		check_va_guard();
	}
	// arm64 Linux has no native long double yet; cgen_main.c checks none there
	if (!(t.arch == TYG_ARCH_ARM64 && t.os == TYG_OS_LINUX && t.output == TYG_OUTPUT_OBJECT)) build_long_double();
	check(tyg_module_write(m, out));
	tyg_module_free(m);
	return 0;
}
