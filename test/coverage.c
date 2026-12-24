// Public API the other generators leave out: tyg_sig_noalias, tyg_symbol_prototype, tyg_move_dyn,
// tyg_module_trace, tyg_block_current/terminated, tyg_type_void/volatile, TYG_SYM_HIDDEN and every
// TYG_SECF_* flag.
//
//   cc -std=c99 -Iinclude test/coverage.c src/tinygen.c -o coverage
//   ./coverage out.o [linux-x64|linux-arm64|macos-arm64|macos-x64|windows|c]
//
// It checks what it can in the process (the in-process checks run for every target, and exit 1 on
// a failure), then writes the object. run.sh reads the object's symbol visibility and section flags
// with llvm-readobj, and coverage_main.c runs the code.
#include "tinygen.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static tyg_module *m;
static tyg_target target;
static tyg_file file;
static int is_c, is_elf, is_macho;

static void check(int failed) {
	if (failed) {
		fprintf(stderr, "coverage: %s\n", tyg_error(m));
		exit(1);
	}
}

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "coverage.c:%d: %s\n", __LINE__, #cond); exit(1); } } while (0)

static const tyg_type *i64t(void) { return tyg_type_scalar(m, TYG_I64); }
static const tyg_type *ptrt(void) { return tyg_type_ptr(m); }

static int parse_target(char const *name, tyg_target *t) {
	*t = (tyg_target){TYG_ARCH_X64, TYG_OS_LINUX, 1, 1, TYG_OUTPUT_OBJECT, 0, TYG_OPT_DEFAULT};
	if (strcmp(name, "linux-x64") == 0) return 1;
	if (strcmp(name, "windows") == 0) { t->os = TYG_OS_WINDOWS; return 1; }
	if (strcmp(name, "macos-x64") == 0) { t->os = TYG_OS_DARWIN; return 1; }
	if (strcmp(name, "c") == 0) { *t = tyg_host_target(); t->output = TYG_OUTPUT_C; return 1; }
	t->arch = TYG_ARCH_ARM64;
	if (strcmp(name, "linux-arm64") == 0) return 1;
	if (strcmp(name, "macos-arm64") == 0) { t->os = TYG_OS_DARWIN; return 1; }
	return 0;
}

// void tg_move_dyn(void *dst, void *src, long long n) { memmove(dst, src, n); } with tyg_move_dyn
static void build_move_dyn(void) {
	const tyg_type *params[3] = {ptrt(), ptrt(), i64t()};
	tyg_sig *sig = tyg_sig_new(m, tyg_type_void(m), params, 3, 0);
	tyg_proc *p = tyg_proc_begin(m, tyg_symbol(m, "tg_move_dyn", TYG_SYM_FUNC | TYG_SYM_GLOBAL), sig);
	tyg_move_dyn(p, tyg_param(p, 0), tyg_param(p, 1), tyg_param(p, 2));
	tyg_ret_void(p);
	check(tyg_proc_end(p));
}

// void tg_noalias_add(long long *restrict a, long long *restrict b) { *a += *b; }
// `with` marks both parameters noalias
static int build_noalias(tyg_module *mod, const char *name, int with) {
	m = mod;
	const tyg_type *params[2] = {ptrt(), ptrt()};
	tyg_sig *sig = tyg_sig_new(m, tyg_type_void(m), params, 2, 0);
	if (with) {
		CHECK(tyg_sig_noalias(sig, 0) == 0);
		CHECK(tyg_sig_noalias(sig, 1) == 0);
	}
	tyg_proc *p = tyg_proc_begin(m, tyg_symbol(m, name, TYG_SYM_FUNC | TYG_SYM_GLOBAL), sig);
	tyg_val sum = tyg_bin(p, TYG_ADD, tyg_load(p, TYG_I64, tyg_at_val(tyg_param(p, 0), 0)),
	                      tyg_load(p, TYG_I64, tyg_at_val(tyg_param(p, 1), 0)));
	tyg_store(p, tyg_at_val(tyg_param(p, 0), 0), sum);
	tyg_ret_void(p);
	return tyg_proc_end(p);
}

static int count_of(const char *text, const char *word) {
	int n = 0;
	for (const char *s = text; (s = strstr(s, word)) != NULL; s += strlen(word)) n++;
	return n;
}

static void emit_copy(tyg_module *mod, uint8_t **copy, size_t *size) {
	const uint8_t *bytes;
	CHECK(tyg_module_emit(mod, &bytes, size) == 0);
	*copy = malloc(*size + 1);
	memcpy(*copy, bytes, *size);
	(*copy)[*size] = 0;
}

// tyg_sig_noalias: the C output has `restrict` for the marked parameters and only then; an
// object is byte for byte the one without the mark. The bad arguments fail and set the error.
static void test_noalias(void) {
	tyg_module *a = tyg_module_new(target, "noalias.tg"), *b = tyg_module_new(target, "noalias.tg");
	CHECK(a && b);
	CHECK(build_noalias(a, "tg_na", 1) == 0);
	CHECK(build_noalias(b, "tg_na", 0) == 0);
	uint8_t *with, *without;
	size_t nwith, nwithout;
	emit_copy(a, &with, &nwith);
	emit_copy(b, &without, &nwithout);
	if (is_c) {
		// the prelude defines TYG_RESTRICT; the marked parameters use it, in the prototype and the definition
		CHECK(count_of((char *)with, "TYG_RESTRICT") == count_of((char *)without, "TYG_RESTRICT") + 4);
	} else {
		CHECK(nwith == nwithout && memcmp(with, without, nwith) == 0);
	}
	free(with);
	free(without);
	const tyg_type *params[2] = {ptrt(), i64t()};
	tyg_sig *sig = tyg_sig_new(a, tyg_type_void(a), params, 2, 0);
	tyg_error_clear(a);
	CHECK(tyg_sig_noalias(sig, 1) != 0 && tyg_error(a) != NULL); // not a pointer
	CHECK(tyg_sig_noalias(sig, 2) != 0 && tyg_sig_noalias(sig, -1) != 0);
	CHECK(tyg_sig_noalias(NULL, 0) != 0);
	CHECK(tyg_sig_noalias(sig, 0) == 0);
	tyg_module_free(a);
	tyg_module_free(b);
	m = NULL;
}

// long long tg_proto_callee(long long n) { return n + 1; }, with its prototype given first, and
// void *tg_proto_addr(void) { return &tg_proto_callee; }: C needs the prototype to take the address
static void build_proto(void) {
	const tyg_type *params[1] = {i64t()};
	tyg_sig *sig = tyg_sig_new(m, i64t(), params, 1, 0);
	tyg_sym callee = tyg_symbol(m, "tg_proto_callee", TYG_SYM_FUNC | TYG_SYM_GLOBAL);
	check(tyg_symbol_prototype(m, callee, sig));
	tyg_sym data = tyg_symbol(m, "tg_proto_not_func", TYG_SYM_GLOBAL);
	CHECK(tyg_symbol_prototype(m, data, sig) != 0); // a data symbol has no prototype
	CHECK(tyg_symbol_prototype(m, callee, NULL) != 0);
	CHECK(tyg_symbol_prototype(m, TYG_NO_SYM, sig) != 0);
	CHECK(tyg_symbol_prototype(m, 9999, sig) != 0);
	CHECK(tyg_symbol_prototype(NULL, callee, sig) != 0);
	tyg_error_clear(m);
	tyg_proc *p = tyg_proc_begin(m, callee, sig);
	tyg_ret(p, tyg_bin(p, TYG_ADD, tyg_param(p, 0), tyg_iconst(p, TYG_I64, 1)));
	check(tyg_proc_end(p));
	tyg_sig *asig = tyg_sig_new(m, ptrt(), NULL, 0, 0);
	p = tyg_proc_begin(m, tyg_symbol(m, "tg_proto_addr", TYG_SYM_FUNC | TYG_SYM_GLOBAL), asig);
	tyg_ret(p, tyg_addr_of(p, tyg_at_sym(callee, 0)));
	check(tyg_proc_end(p));
}

// The block calls: the entry block is current and open, a jump closes it, a new block opens
static void build_blocks(void) {
	const tyg_type *params[1] = {i64t()};
	tyg_sig *sig = tyg_sig_new(m, i64t(), params, 1, 0);
	tyg_proc *p = tyg_proc_begin(m, tyg_symbol(m, "tg_blocks", TYG_SYM_FUNC | TYG_SYM_GLOBAL), sig);
	tyg_block entry = tyg_block_current(p);
	CHECK(tyg_block_terminated(p) == 0);
	tyg_block next = tyg_block_new(p);
	CHECK(tyg_block_current(p) == entry); // new does not switch
	tyg_val v = tyg_bin(p, TYG_ADD, tyg_param(p, 0), tyg_iconst(p, TYG_I64, 2));
	tyg_jump(p, next);
	CHECK(tyg_block_terminated(p) == 1);
	tyg_block_set(p, next);
	CHECK(tyg_block_current(p) == next && tyg_block_terminated(p) == 0);
	tyg_ret(p, v);
	CHECK(tyg_block_terminated(p) == 1);
	check(tyg_proc_end(p));
}

// tyg_type_void is the void scalar; tyg_type_volatile keeps the size and alignment, and its DWARF
// type is a DW_TAG_volatile_type, which run.sh looks for. long long tg_volatile(void) { volatile int v = 7; return v; }
static void build_volatile(void) {
	CHECK(tyg_type_void(m) == tyg_type_scalar(m, TYG_VOID) && tyg_type_size(tyg_type_void(m)) == 0);
	const tyg_type *i32 = tyg_type_scalar(m, TYG_I32);
	const tyg_type *vol = tyg_type_volatile(m, i32);
	CHECK(vol != NULL && tyg_type_size(vol) == tyg_type_size(i32) && tyg_type_align(vol) == tyg_type_align(i32));
	CHECK(tyg_type_volatile(m, NULL) == NULL);
	tyg_error_clear(m);
	tyg_sig *sig = tyg_sig_new(m, i64t(), NULL, 0, 0);
	tyg_proc *p = tyg_proc_begin(m, tyg_symbol(m, "tg_volatile", TYG_SYM_FUNC | TYG_SYM_GLOBAL), sig);
	tyg_local v = tyg_local_new(p, 4, 4);
	tyg_loc(p, file, 10, 1);
	tyg_store_volatile(p, tyg_at_local(v, 0), tyg_iconst(p, TYG_I32, 7));
	tyg_debug_var(p, "v", vol, tyg_at_local(v, 0), file, 10);
	tyg_ret(p, tyg_convert(p, TYG_SEXT, TYG_I64, tyg_load_volatile(p, TYG_I32, tyg_at_local(v, 0))));
	check(tyg_proc_end(p));
}

// Visibility: the symbol kinds one object holds. run.sh reads them back.
static void build_visibility(void) {
	int one = 1;
	tyg_sig *sig = tyg_sig_new(m, i64t(), NULL, 0, 0);
	static const struct { const char *name; unsigned flags; int64_t value; } fns[] = {
		{"tg_vis_default", TYG_SYM_GLOBAL, 1},
		{"tg_vis_hidden", TYG_SYM_GLOBAL | TYG_SYM_HIDDEN, 2},
		{"tg_vis_protected", TYG_SYM_GLOBAL | TYG_SYM_PROTECTED, 3},
		{"tg_vis_hidden_protected", TYG_SYM_GLOBAL | TYG_SYM_HIDDEN | TYG_SYM_PROTECTED, 4},
		{"tg_vis_local", 0, 5},
	};
	for (int i = 0; i < 5; i++) {
		tyg_proc *p = tyg_proc_begin(m, tyg_symbol(m, fns[i].name, TYG_SYM_FUNC | fns[i].flags), sig);
		tyg_ret(p, tyg_iconst(p, TYG_I64, fns[i].value));
		check(tyg_proc_end(p));
	}
	check(tyg_data(m, tyg_symbol(m, "tg_vis_data_default", TYG_SYM_GLOBAL), TYG_SECTION_DATA, &one, 4, 4));
	check(tyg_data(m, tyg_symbol(m, "tg_vis_data_hidden", TYG_SYM_GLOBAL | TYG_SYM_HIDDEN), TYG_SECTION_DATA, &one, 4, 4));
	// a function that reads the hidden data, so the C and the object have a use of it
	tyg_sym hid = tyg_symbol(m, "tg_vis_data_hidden", TYG_SYM_GLOBAL | TYG_SYM_HIDDEN);
	tyg_proc *p = tyg_proc_begin(m, tyg_symbol(m, "tg_vis_read", TYG_SYM_FUNC | TYG_SYM_GLOBAL), sig);
	tyg_ret(p, tyg_convert(p, TYG_SEXT, TYG_I64, tyg_load(p, TYG_I32, tyg_at_sym(hid, 0))));
	check(tyg_proc_end(p));
}

// Every TYG_SECF_* flag alone and together, in a section named for the target's format. The
// symbol names tell run.sh which section to look at: tg_sec_<kind>.
static void build_sections(void) {
	static const struct { const char *kind; unsigned flags; } kinds[] = {
		{"ro", 0},
		{"rw", TYG_SECF_WRITE},
		{"zero", TYG_SECF_ZERO},
		{"rwzero", TYG_SECF_WRITE | TYG_SECF_ZERO},
		{"x", TYG_SECF_EXEC},
		{"tls", TYG_SECF_TLS},
		{"rwtls", TYG_SECF_WRITE | TYG_SECF_TLS},
		{"tlszero", TYG_SECF_WRITE | TYG_SECF_TLS | TYG_SECF_ZERO},
	};
	static const int32_t init[4] = {11, 22, 33, 44};
	for (int i = 0; i < 8; i++) {
		char sec[64], sym[64];
		unsigned flags = kinds[i].flags;
		int tls = (flags & TYG_SECF_TLS) != 0;
		if (tls && !is_elf) {
			// elsewhere a thread local named section fails, with the module still usable
			CHECK(tyg_data_named(m, tyg_symbol(m, "tg_no_tls", TYG_SYM_GLOBAL), is_macho ? "__DATA,tg_no_tls" : "tg_no_tls", flags, init, 4, 4) != 0);
			tyg_error_clear(m);
			continue;
		}
		if (is_macho) snprintf(sec, sizeof sec, "%s,tg_%s", flags == 0 || (flags & TYG_SECF_EXEC) ? "__TEXT" : "__DATA", kinds[i].kind);
		else snprintf(sec, sizeof sec, "%stg_%s", is_elf ? "." : "", kinds[i].kind);
		snprintf(sym, sizeof sym, "tg_sec_%s", kinds[i].kind);
		int64_t size = (flags & TYG_SECF_ZERO) ? 16 : 4;
		check(tyg_data_named(m, tyg_symbol(m, sym, TYG_SYM_GLOBAL | (tls ? TYG_SYM_TLS : 0)), sec, flags, (flags & TYG_SECF_ZERO) ? NULL : init, size, 4));
		// a second definition in the section must give the same flags
		snprintf(sym, sizeof sym, "tg_sec_%s_2", kinds[i].kind);
		check(tyg_data_named(m, tyg_symbol(m, sym, TYG_SYM_GLOBAL | (tls ? TYG_SYM_TLS : 0)), sec, flags, (flags & TYG_SECF_ZERO) ? NULL : init, size, 4));
		snprintf(sym, sizeof sym, "tg_sec_%s_3", kinds[i].kind);
		// 0, TLS and ZERO keep their meaning; only WRITE flips, so the refusal can only be the flags
		CHECK(tyg_data_named(m, tyg_symbol(m, sym, TYG_SYM_GLOBAL), sec, flags ^ TYG_SECF_WRITE, (flags & TYG_SECF_ZERO) ? NULL : init, 4, 4) != 0);
		CHECK(tyg_error(m) != NULL && strstr(tyg_error(m), "other flags") != NULL);
		tyg_error_clear(m);
	}
	// code in the exec section
	char sec[64];
	if (is_macho) snprintf(sec, sizeof sec, "__TEXT,tg_x");
	else snprintf(sec, sizeof sec, "%stg_x", is_elf ? "." : "");
	tyg_sig *sig = tyg_sig_new(m, i64t(), NULL, 0, 0);
	tyg_proc *p = tyg_proc_begin(m, tyg_symbol(m, "tg_in_x", TYG_SYM_FUNC | TYG_SYM_GLOBAL), sig);
	check(tyg_proc_section(p, sec));
	tyg_ret(p, tyg_iconst(p, TYG_I64, 42));
	check(tyg_proc_end(p));
}

// tyg_module_trace: the stages nest, each begin has its end, names are set, and NULL, NULL stops it
struct trace { int begins, ends, depth, max_depth, bad, after_off; };
static void trace_begin(void *ctx, const char *name) {
	struct trace *t = ctx;
	t->begins++;
	if (name == NULL || name[0] == 0) t->bad++;
	if (++t->depth > t->max_depth) t->max_depth = t->depth;
}
static void trace_end(void *ctx) {
	struct trace *t = ctx;
	t->ends++;
	if (--t->depth < 0) t->bad++;
}

static void test_trace(void) {
	struct trace t;
	memset(&t, 0, sizeof t);
	tyg_module *tm = tyg_module_new(target, "trace.tg");
	CHECK(tm);
	tyg_module_trace(tm, trace_begin, trace_end, &t);
	m = tm;
	CHECK(build_noalias(tm, "tg_traced", 0) == 0);
	uint8_t *copy;
	size_t size;
	emit_copy(tm, &copy, &size);
	free(copy);
	CHECK(t.begins > 0 && t.begins == t.ends && t.depth == 0 && t.bad == 0);
	int seen = t.begins;
	tyg_module_trace(tm, NULL, NULL, NULL);
	CHECK(build_noalias(tm, "tg_traced_2", 0) == 0);
	emit_copy(tm, &copy, &size);
	free(copy);
	CHECK(t.begins == seen); // off again
	tyg_module_trace(tm, trace_begin, NULL, &t); // a missing end is no crash
	CHECK(build_noalias(tm, "tg_traced_3", 0) == 0);
	tyg_module_free(tm);
	m = NULL;
}

// The targets without a native writer fail at tyg_module_new, with no module to leave behind
static void test_unsupported_target(void) {
	tyg_target t = {TYG_ARCH_ARM64, TYG_OS_WINDOWS, 1, 1, TYG_OUTPUT_OBJECT, 0, TYG_OPT_DEFAULT};
	CHECK(tyg_module_new(t, "x.tg") == NULL);
	t.arch = TYG_ARCH_ANY;
	t.os = TYG_OS_LINUX;
	CHECK(tyg_module_new(t, "x.tg") == NULL);
}

int main(int argc, char **argv) {
	if (argc < 3 || !parse_target(argv[2], &target)) {
		fprintf(stderr, "usage: coverage out.o linux-x64|linux-arm64|macos-arm64|macos-x64|windows|c [fast|o2|o3]\n");
		return 2;
	}
	for (int i = 3; i < argc; i++) {
		if (strcmp(argv[i], "fast") == 0) target.opt = TYG_OPT_FAST;
		if (strcmp(argv[i], "o2") == 0) target.opt = TYG_OPT_O2;
		if (strcmp(argv[i], "o3") == 0) target.opt = TYG_OPT_O3;
	}
	is_c = target.output == TYG_OUTPUT_C;
	is_elf = !is_c ? target.os == TYG_OS_LINUX : 0;
	is_macho = !is_c ? target.os == TYG_OS_DARWIN : 0;
	test_unsupported_target();
	test_noalias();
	test_trace();
	m = tyg_module_new(target, "coverage.tg");
	if (!m) { fprintf(stderr, "no module\n"); return 1; }
	file = tyg_debug_file(m, "coverage.tg");
	build_move_dyn();
	CHECK(build_noalias(m, "tg_noalias_add", 1) == 0);
	build_proto();
	build_blocks();
	build_volatile();
	build_visibility();
	// the C output has the named sections as attributes: the thread local ones and the zero ones
	// stay out of it where the C compiler has no such section
	if (!is_c) build_sections();
	check(tyg_module_write(m, argv[1]));
	tyg_module_free(m);
	return 0;
}
