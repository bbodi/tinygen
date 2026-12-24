// Frames at and past the size the lowerings accept.
//
//   cc -std=c99 -Iinclude test/frame.c src/tinygen.c -o frame
//   ./frame frame.o [linux-x64|linux-arm64|macos-arm64|macos-x64|windows] [fast|o2|o3]
//
// Before it writes the object, it checks on x64 System V, Win64 and arm64 that a procedure whose
// frame is too large fails in tyg_proc_end, with the module still usable. The object holds the
// large but legal frames, which frame_main.c runs.
#include "tinygen.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static tyg_module *m;
static tyg_opt opt; // of every module here

static void check(int failed) {
	if (failed) {
		fprintf(stderr, "tinygen: %s\n", tyg_error(m));
		exit(1);
	}
}

static const tyg_type *i64t(void) { return tyg_type_scalar(m, TYG_I64); }

static int parse_target(char const *name, tyg_target *t) {
	*t = (tyg_target){TYG_ARCH_X64, TYG_OS_LINUX, 1, 1};
	t->opt = opt;
	if (strcmp(name, "linux-x64") == 0) return 1;
	if (strcmp(name, "windows") == 0) { t->os = TYG_OS_WINDOWS; return 1; }
	if (strcmp(name, "macos-x64") == 0) { t->os = TYG_OS_DARWIN; return 1; }
	t->arch = TYG_ARCH_ARM64;
	if (strcmp(name, "linux-arm64") == 0) return 1;
	if (strcmp(name, "macos-arm64") == 0) { t->os = TYG_OS_DARWIN; return 1; }
	return 0;
}

// long long name(long long n) { volatile char a[size]; a[0] = n; a[size-1] = n*2; return a[0] + a[size-1]; }
// with `count` such arrays, each stored to at both ends; a failing one is built the same way
static int build_locals(char const *name, int count, int64_t size, int64_t align) {
	const tyg_type *params[1] = {i64t()};
	tyg_sig *sig = tyg_sig_new(m, i64t(), params, 1, 0);
	tyg_proc *p = tyg_proc_begin(m, tyg_symbol(m, name, TYG_SYM_FUNC | TYG_SYM_GLOBAL), sig);
	tyg_val n = tyg_param(p, 0);
	tyg_val sum = tyg_iconst(p, TYG_I64, 0);
	for (int i = 0; i < count; i++) {
		tyg_local a = tyg_local_new(p, size, align);
		int64_t end = size - 8 > 0x7fffffff ? 0 : size - 8; // the builder refuses offsets past 32 bits itself
		tyg_store_volatile(p, tyg_at_local(a, 0), n);
		tyg_store_volatile(p, tyg_at_local(a, end), tyg_bin(p, TYG_MUL, n, tyg_iconst(p, TYG_I64, 2)));
		sum = tyg_bin(p, TYG_ADD, sum, tyg_load_volatile(p, TYG_I64, tyg_at_local(a, 0)));
		sum = tyg_bin(p, TYG_ADD, sum, tyg_load_volatile(p, TYG_I64, tyg_at_local(a, end)));
	}
	tyg_ret(p, sum);
	return tyg_proc_end(p);
}

static void expect_refused(char const *target, char const *what, int count, int64_t size, int64_t align) {
	tyg_target t;
	if (!parse_target(target, &t)) exit(2);
	m = tyg_module_new(t, "frame.tg");
	if (!m) { fprintf(stderr, "no module\n"); exit(1); }
	if (build_locals("tg_too_big", count, size, align) == 0 || strstr(tyg_error(m), "stack frame too large") == NULL) {
		fprintf(stderr, "frame %s, %s: expected \"stack frame too large\", got \"%s\"\n", target, what, tyg_error(m));
		exit(1);
	}
	// the module goes on: a procedure of the same name builds after the refused one
	check(build_locals("tg_too_big", 1, 4096, 8));
	tyg_module_free(m);
}

// A record of `size` bytes passed by value: a callee taking it as its only parameter, or a caller
// passing the memory behind its pointer parameter to an external function (no big local, so only
// the ABI sees the size). Sizes past the frame limit must fail the procedure and not truncate to
// a smaller copy.
static int build_byval(char const *name, int caller, int64_t size) {
	tyg_field f = {i64t(), 0};
	const tyg_type *rec = tyg_type_record(m, size, 8, &f, 1);
	const tyg_type *recs[1] = {rec};
	const tyg_type *ptrs[1] = {tyg_type_ptr(m)};
	tyg_sig *by_value = tyg_sig_new(m, i64t(), recs, 1, 0);
	tyg_sig *by_ptr = tyg_sig_new(m, i64t(), ptrs, 1, 0);
	tyg_proc *p = tyg_proc_begin(m, tyg_symbol(m, name, TYG_SYM_FUNC | TYG_SYM_GLOBAL), caller ? by_ptr : by_value);
	if (caller) {
		tyg_arg arg = tyg_arg_mem(tyg_at_val(tyg_param(p, 0), 0));
		tyg_sym ext = tyg_symbol(m, "tg_byval_ext", TYG_SYM_FUNC | TYG_SYM_GLOBAL);
		tyg_ret(p, tyg_call(p, by_value, tyg_direct(ext), &arg, 1, NULL, NULL));
	} else {
		tyg_ret(p, tyg_load(p, TYG_I64, tyg_at_val(tyg_param(p, 0), 0)));
	}
	return tyg_proc_end(p);
}

// refused: 0 when the target passes the record by pointer to the caller's copy, so a callee has
// nothing to copy and builds
static void expect_byval(char const *target, char const *what, int caller, int64_t size, int refused) {
	tyg_target t;
	int failed;
	if (!parse_target(target, &t)) exit(2);
	m = tyg_module_new(t, "frame.tg");
	if (!m) { fprintf(stderr, "no module\n"); exit(1); }
	failed = build_byval("tg_byval", caller, size) != 0;
	if (refused ? !failed || strstr(tyg_error(m), "too large") == NULL : failed) {
		fprintf(stderr, "frame %s, %s: expected a \"too large\" failure, got %s\"%s\"\n", target, what,
		        failed ? "" : "success, ", tyg_error(m) ? tyg_error(m) : "");
		exit(1);
	}
	tyg_module_free(m);
}

int main(int argc, char **argv) {
	if (argc < 3) {
		fprintf(stderr, "usage: frame out.o linux-x64|linux-arm64|macos-arm64|macos-x64|windows [fast|o2|o3]\n");
		return 2;
	}
	if (argc > 3) {
		if (strcmp(argv[3], "fast") == 0) opt = TYG_OPT_FAST;
		else if (strcmp(argv[3], "o2") == 0) opt = TYG_OPT_O2;
		else if (strcmp(argv[3], "o3") == 0) opt = TYG_OPT_O3;
		else { fprintf(stderr, "bad level %s\n", argv[3]); return 2; }
	}
	char const *targets[4] = {"linux-x64", "windows", "linux-arm64", "macos-arm64"};
	for (int i = 0; i < 4; i++) {
		expect_refused(targets[i], "two 0x60000000 locals", 2, 0x60000000, 8);
		expect_refused(targets[i], "one 1 << 40 local", 1, (int64_t)1 << 40, 8);
		expect_refused(targets[i], "two 0x20000000 locals, 64 aligned", 2, 0x20000000, 64);
		expect_refused(targets[i], "one 0x7ffffff8 local", 1, 0x7ffffff8, 8);
		for (int caller = 0; caller < 2; caller++) {
			char const *side = caller ? "caller" : "callee";
			int refused = caller ? 1 : i == 0; // i 0 is linux-x64, the one by-value target
			expect_byval(targets[i], side, caller, ((int64_t)1 << 31) + 16, refused);
			expect_byval(targets[i], side, caller, ((int64_t)3 << 30), refused);
			expect_byval(targets[i], side, caller, ((int64_t)1 << 32) + 16, refused);
		}
	}

	tyg_target t;
	if (!parse_target(argv[2], &t)) { fprintf(stderr, "bad target %s\n", argv[2]); return 2; }
	m = tyg_module_new(t, "frame.tg");
	if (!m) { fprintf(stderr, "no module\n"); return 1; }
	check(build_locals("tg_frame_64k", 1, 64 * 1024, 8));
	check(build_locals("tg_frame_16m", 1, 16 * 1024 * 1024, 8));
	check(build_locals("tg_frame_16m_2", 2, 8 * 1024 * 1024, 16));
	check(build_locals("tg_frame_aligned", 1, 1024 * 1024, 64)); // over-aligned, in the raw area
	check(tyg_module_write(m, argv[1]));
	tyg_module_free(m);
	return 0;
}
