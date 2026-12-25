/* Bad input to the public module calls: NULL modules, sizes past the limit, and a growth that
 * would overflow. Each must fail cleanly. Build with -fsanitize=address,undefined to catch a
 * hang or an overflow as well. */
#if defined(__unix__) || defined(__APPLE__)
#define _POSIX_C_SOURCE 200809L
#include <sys/stat.h>
#elif defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif
#include "tinygen.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int failures;

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static tyg_module *new_output_module(tyg_os os, tyg_output output) {
	tyg_target t = tyg_host_target();
	t.os = os;
	t.arch = TYG_ARCH_X64;
	t.output = output;
	return tyg_module_new(t, "limits.c");
}

static tyg_module *new_module(tyg_os os) {
	return new_output_module(os, TYG_OUTPUT_OBJECT);
}

static void null_module(void) {
	const uint8_t *bytes = NULL;
	size_t size = 0;
	CHECK(tyg_module_emit(NULL, &bytes, &size) != 0);
	CHECK(tyg_module_write(NULL, "x.o") != 0);
	CHECK(tyg_module_language(NULL, 2) != 0);
	CHECK(tyg_error(NULL) == NULL);
	tyg_error_clear(NULL);
	tyg_c_header(NULL, "x");
	tyg_module_trace(NULL, NULL, NULL, NULL);
	tyg_module_free(NULL);
	CHECK(tyg_symbol(NULL, "a", 0) == TYG_NO_SYM);
	CHECK(tyg_symbol(NULL, NULL, 0) == TYG_NO_SYM);
	CHECK(tyg_symbol_local(NULL, "a", 0) == TYG_NO_SYM);
	CHECK(tyg_symbol_add_flags(NULL, 0, 0) != 0);
	CHECK(tyg_data(NULL, 0, TYG_SECTION_DATA, "", 1, 1) != 0);
	CHECK(tyg_data_reloc(NULL, 0, 0, 8, 0, 0) != 0);
	CHECK(tyg_data_begin(NULL, 0, TYG_SECTION_DATA, 1) != 0);
	tyg_data_bytes(NULL, "", 1);
	tyg_data_zero(NULL, 1);
	tyg_data_ptr(NULL, 0, 0);
	CHECK(tyg_data_end(NULL) != 0);
	CHECK(tyg_data_named(NULL, 0, ".x", 0, "", 1, 1) != 0);
	CHECK(tyg_alias(NULL, 0, 1) != 0);
	CHECK(tyg_common(NULL, 0, 1, 1) != 0);
	CHECK(tyg_debug_file(NULL, "a.c") == 0);
	CHECK(tyg_debug_global(NULL, "g", NULL, 0, 0, 0) != 0);
}

static void null_args(void) {
	tyg_module *m = new_module(TYG_OS_LINUX);
	const uint8_t *bytes = NULL;
	size_t size = 0;
	CHECK(m != NULL);
	CHECK(tyg_module_emit(m, NULL, &size) != 0);
	CHECK(tyg_module_emit(m, &bytes, NULL) != 0);
	CHECK(tyg_error(m) != NULL);
	tyg_error_clear(m);
	CHECK(tyg_symbol(m, NULL, 0) == TYG_NO_SYM);
	CHECK(tyg_debug_file(m, NULL) == 0);
	tyg_module_free(m);
}

static void data_zero_overflow(void) {
	tyg_module *m = new_module(TYG_OS_LINUX);
	tyg_sym s = tyg_symbol(m, "big", TYG_SYM_GLOBAL);
	CHECK(tyg_data_begin(m, s, TYG_SECTION_DATA, 8) == 0);
	tyg_data_zero(m, INT64_MAX - 4);
	CHECK(tyg_error(m) != NULL);
	CHECK(tyg_data_end(m) != 0);
	tyg_error_clear(m);
	/* two zero runs that together pass the limit, each alone under it */
	CHECK(tyg_data_begin(m, s, TYG_SECTION_DATA, 8) == 0);
	tyg_data_zero(m, 0x40000000);
	CHECK(tyg_error(m) == NULL);
	tyg_data_zero(m, 0x40000000);
	CHECK(tyg_error(m) != NULL);
	CHECK(tyg_data_end(m) != 0);
	tyg_module_free(m);
}

static void bss_sum(void) {
	tyg_module *m = new_module(TYG_OS_LINUX);
	tyg_sym a = tyg_symbol(m, "a", TYG_SYM_GLOBAL);
	tyg_sym b = tyg_symbol(m, "b", TYG_SYM_GLOBAL);
	tyg_sym c = tyg_symbol(m, "c", TYG_SYM_GLOBAL);
	CHECK(tyg_data(m, a, TYG_SECTION_BSS, NULL, 0x60000000, 16) == 0);
	CHECK(tyg_data(m, b, TYG_SECTION_BSS, NULL, 0x60000000, 16) != 0); /* 3 GiB in total */
	CHECK(tyg_error(m) != NULL);
	tyg_error_clear(m);
	CHECK(tyg_data(m, b, TYG_SECTION_BSS, NULL, INT64_MAX - 4, 1) != 0);
	CHECK(tyg_data(m, b, TYG_SECTION_BSS, NULL, 1, INT64_MAX) != 0);
	CHECK(tyg_data(m, b, TYG_SECTION_TBSS, NULL, 0x7fffffff, 1) == 0);
	CHECK(tyg_data(m, c, TYG_SECTION_TBSS, NULL, 1, 1) != 0);
	CHECK(tyg_data_named(m, c, ".nb", TYG_SECF_WRITE | TYG_SECF_ZERO, NULL, INT64_MAX - 4, 1) != 0);
	CHECK(tyg_data_named(m, c, ".nb", TYG_SECF_WRITE | TYG_SECF_ZERO, NULL, 0x7fffffff, 1) == 0);
	CHECK(tyg_common(m, tyg_symbol(m, "d", TYG_SYM_GLOBAL), INT64_MAX, 1) != 0);
	tyg_module_free(m);
}

static void data_sum(void) {
	tyg_module *m = new_module(TYG_OS_LINUX);
	tyg_sym a = tyg_symbol(m, "a", TYG_SYM_GLOBAL);
	char byte = 1;
	CHECK(tyg_data(m, a, TYG_SECTION_DATA, &byte, INT64_MAX, 1) != 0);
	CHECK(tyg_data(m, a, TYG_SECTION_DATA, NULL, INT64_MAX - 4, 1) != 0);
	CHECK(tyg_data(m, a, TYG_SECTION_DATA, &byte, 1, 1) == 0);
	tyg_module_free(m);
}

static int contains(const uint8_t *bytes, size_t size, const char *needle) {
	size_t n = strlen(needle);
	for (size_t i = 0; i + n <= size; i++) {
		if (memcmp(bytes + i, needle, n) == 0) return 1;
	}
	return 0;
}

/* A rejected section must not be created: the object has no empty section of that name. */
static void ghost_section(void) {
	tyg_module *m = new_module(TYG_OS_LINUX);
	tyg_sym ghost = tyg_symbol(m, "ghost", TYG_SYM_GLOBAL);
	tyg_sym real = tyg_symbol(m, "real", TYG_SYM_GLOBAL);
	const uint8_t *bytes = NULL;
	size_t size = 0;
	CHECK(tyg_data_named(m, ghost, ".ghost", TYG_SECF_WRITE | TYG_SECF_ZERO, NULL, (int64_t)3 << 30, 1) != 0);
	CHECK(tyg_error(m) != NULL);
	tyg_error_clear(m);
	CHECK(tyg_data_named(m, ghost, ".ghost2", TYG_SECF_WRITE | TYG_SECF_ZERO, NULL, 1, (int64_t)3 << 30) != 0);
	tyg_error_clear(m);
	CHECK(tyg_data_named(m, real, ".real", TYG_SECF_WRITE | TYG_SECF_ZERO, NULL, 16, 8) == 0);
	CHECK(tyg_module_emit(m, &bytes, &size) == 0);
	CHECK(contains(bytes, size, ".real"));
	CHECK(!contains(bytes, size, ".ghost"));
	tyg_module_free(m);
}

/* dyld reads __mod_init_func and __mod_term_func as pointer arrays, so zero fill would put them at
 * file offset 0, over the headers. */
static void macho_mod_funcs(void) {
	tyg_module *m = new_module(TYG_OS_DARWIN);
	tyg_sym s = tyg_symbol(m, "s", TYG_SYM_GLOBAL);
	unsigned zero = TYG_SECF_WRITE | TYG_SECF_ZERO;
	CHECK(tyg_data_named(m, s, "__DATA,__mod_init_func", zero, NULL, 8, 8) != 0);
	CHECK(tyg_error(m) != NULL);
	tyg_error_clear(m);
	CHECK(tyg_data_named(m, s, "__DATA_CONST,__mod_init_func", zero, NULL, 8, 8) != 0);
	CHECK(tyg_data_named(m, s, "__mod_init_func", zero, NULL, 8, 8) != 0);
	CHECK(tyg_data_named(m, s, "__DATA,__mod_term_func", zero, NULL, 8, 8) != 0);
	CHECK(tyg_data_named(m, s, "__mod_term_func", zero, NULL, 8, 8) != 0);
	tyg_error_clear(m);
	CHECK(tyg_data_named(m, s, "__DATA,__zeroed", zero, NULL, 8, 8) == 0);
	{
		char ptr[8] = {0};
		tyg_sym t = tyg_symbol(m, "t", TYG_SYM_GLOBAL);
		CHECK(tyg_data_named(m, t, "__DATA,__mod_init_func", TYG_SECF_WRITE, ptr, 8, 8) == 0);
	}
	tyg_module_free(m);
}

static int has_text(const char *s, const char *needle) {
	return s != NULL && strstr(s, needle) != NULL;
}

/* Defines `name` as an empty void procedure. With `leave_open` the procedure stays open and is
 * returned; otherwise it is ended and NULL comes back. */
static tyg_proc *define_empty(tyg_module *m, const char *name, int leave_open) {
	tyg_sig *sig = tyg_sig_new(m, NULL, NULL, 0, 0);
	tyg_sym sym = tyg_symbol(m, name, TYG_SYM_FUNC | TYG_SYM_GLOBAL);
	tyg_proc *p = tyg_proc_begin(m, sym, sig);
	CHECK(sig != NULL && sym != TYG_NO_SYM && p != NULL);
	if (p == NULL) return NULL;
	tyg_ret_void(p);
	if (leave_open) return p;
	CHECK(tyg_proc_end(p) == 0);
	return NULL;
}

/* An emit while a procedure is open fails and says so, and the module stays usable: once the
 * procedure ends, emits succeed again and give the same bytes, all of them. The error outlives
 * the success. */
static void emit_while_open(tyg_output output) {
	tyg_module *m = new_output_module(TYG_OS_LINUX, output);
	const uint8_t *bytes = NULL;
	size_t size = 0;
	uint8_t *copy = NULL;
	size_t size2 = 0;
	int rc2;
	const uint8_t *bytes2 = NULL;
	tyg_proc *p;
	CHECK(m != NULL);
	if (m == NULL) return;
	p = define_empty(m, "f", 1);
	CHECK(tyg_module_emit(m, &bytes, &size) != 0);
	CHECK(bytes == NULL && size == 0); /* a failed emit leaves the outputs alone */
	CHECK(has_text(tyg_error(m), "still being built"));
	CHECK(tyg_module_write(m, ".") != 0); /* fails before it opens anything, so no file is made */
	CHECK(has_text(tyg_error(m), "still being built"));
	if (p != NULL) CHECK(tyg_proc_end(p) == 0);
	CHECK(has_text(tyg_error(m), "still being built")); /* a success does not clear it */
	CHECK(tyg_module_emit(m, &bytes, &size) == 0);
	CHECK(has_text(tyg_error(m), "still being built"));
	CHECK(bytes != NULL && size > 0);
	if (bytes != NULL && size > 0) {
		copy = malloc(size); /* the next emit rewrites the buffer, so keep every byte */
		CHECK(copy != NULL);
		if (copy != NULL) memcpy(copy, bytes, size);
	}
	rc2 = tyg_module_emit(m, &bytes2, &size2);
	CHECK(rc2 == 0);
	if (rc2 == 0) {
		CHECK(size2 == size && bytes2 != NULL);
		if (copy != NULL && bytes2 != NULL && size2 == size) CHECK(memcmp(copy, bytes2, size) == 0);
	}
	free(copy);
	tyg_error_clear(m);
	CHECK(tyg_error(m) == NULL);
	/* an aborted procedure closes the gate too, and a later procedure still lands in the output */
	p = define_empty(m, "g", 1);
	CHECK(tyg_module_emit(m, &bytes, &size) != 0);
	CHECK(has_text(tyg_error(m), "still being built"));
	tyg_proc_abort(p);
	tyg_error_clear(m);
	/* the abort drops the body, not the symbol it named, so the size is not pinned */
	CHECK(tyg_module_emit(m, &bytes, &size) == 0 && size > 0);
	CHECK(tyg_error(m) == NULL);
	size2 = size;
	define_empty(m, "h", 0);
	CHECK(tyg_module_emit(m, &bytes, &size) == 0 && size > size2);
	tyg_module_free(m);
}

/* True only when nothing is at path, a dangling symlink included. The entry is never opened, so a
 * FIFO cannot block it and a symlink is not followed. Any other error counts as "in the way". */
static int entry_missing(const char *path) {
#if defined(__unix__) || defined(__APPLE__)
	struct stat st;
	return lstat(path, &st) != 0 && errno == ENOENT;
#elif defined(_WIN32)
	/* any existing entry, reparse points included, has attributes */
	return GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND;
#else
	FILE *f = fopen(path, "rb");
	if (f != NULL) fclose(f);
	return f == NULL && errno == ENOENT;
#endif
}

/* MSVC /W3 /WX rejects plain fopen, and the CRT define in src/tinygen.c does not reach this file. */
static FILE *open_read(const char *path) {
#ifdef _MSC_VER
	FILE *f = NULL;
	return fopen_s(&f, path, "rb") == 0 ? f : NULL;
#else
	return fopen(path, "rb");
#endif
}

/* Writes the module to path, which must not exist yet (the caller makes it a fresh, generated
 * name), and checks the file holds exactly the emitted bytes. It removes only what it wrote. */
static void write_fresh(tyg_module *m, const char *path, const uint8_t *bytes, size_t size) {
	FILE *f;
	uint8_t *want, *back = NULL;
	if (path == NULL) { /* standalone run: no scratch path, the in-memory checks are all there is */
		printf("limits: no scratch path given, the file write check is skipped\n");
		return;
	}
	if (!entry_missing(path)) { /* in the way or unknown: never write through it, never remove it */
		printf("FAIL %s:%d: %s is in the way, delete it and run again\n", __FILE__, __LINE__, path);
		failures++;
		return;
	}
	want = malloc(size); /* the write may emit again and reuse the buffer */
	CHECK(want != NULL);
	if (want != NULL) memcpy(want, bytes, size);
	CHECK(tyg_module_write(m, path) == 0);
	CHECK(tyg_error(m) == NULL);
	f = open_read(path);
	CHECK(f != NULL);
	if (f != NULL) {
		back = malloc(size);
		CHECK(back != NULL);
		if (back != NULL) {
			int whole = fread(back, 1, size, f) == size && fgetc(f) == EOF;
			CHECK(whole);
			if (whole && want != NULL) CHECK(memcmp(back, want, size) == 0); /* a short read leaves back unset */
		}
		fclose(f);
	}
	free(back);
	free(want);
	CHECK(remove(path) == 0);
}

/* An empty path and a path that cannot open (a directory) fail with a diagnostic, change nothing,
 * and a retry to a good path succeeds. The tests make no assumption about file permissions. */
static void write_failures(tyg_output output, const char *good) {
	tyg_module *m = new_output_module(TYG_OS_LINUX, output);
	const uint8_t *bytes = NULL;
	size_t size = 0;
	CHECK(m != NULL);
	if (m == NULL) return;
	define_empty(m, "f", 0);
	CHECK(tyg_module_write(m, "") != 0);
	CHECK(has_text(tyg_error(m), "empty path"));
	CHECK(tyg_module_write(m, NULL) != 0);
	CHECK(has_text(tyg_error(m), "empty path"));
	CHECK(tyg_module_write(m, ".") != 0);
	CHECK(has_text(tyg_error(m), "cannot open"));
	CHECK(tyg_module_emit(m, &bytes, &size) == 0 && bytes != NULL && size > 0);
	CHECK(has_text(tyg_error(m), "cannot open")); /* the retry does not clear it */
	tyg_error_clear(m);
	CHECK(tyg_error(m) == NULL);
	if (bytes != NULL && size > 0) write_fresh(m, good, bytes, size);
	tyg_module_free(m);
}

/* Every level makes a module, for an object and for C; any other value is refused. */
static void opt_levels(void) {
	static const tyg_opt good[] = {TYG_OPT_DEFAULT, TYG_OPT_FAST, TYG_OPT_O1, TYG_OPT_O2, TYG_OPT_O3};
	static const tyg_opt bad[] = {(tyg_opt)-1, (tyg_opt)4, (tyg_opt)99};
	static const tyg_output outputs[] = {TYG_OUTPUT_OBJECT, TYG_OUTPUT_C};
	CHECK(TYG_OPT_DEFAULT == 0 && TYG_OPT_FAST == 1 && TYG_OPT_O1 == 0 && TYG_OPT_O2 == 2 && TYG_OPT_O3 == 3);
	for (int o = 0; o < 2; o++) {
		tyg_target t = {TYG_ARCH_X64, TYG_OS_LINUX, 0, TYG_DEBUG_NONE, outputs[o], 0, TYG_OPT_DEFAULT};
		for (size_t i = 0; i < sizeof(good)/sizeof(good[0]); i++) {
			const uint8_t *bytes = NULL;
			size_t size = 0;
			t.opt = good[i];
			tyg_module *m = tyg_module_new(t, "limits.c");
			CHECK(m != NULL);
			if (m == NULL) continue;
			define_empty(m, "f", 0);
			CHECK(tyg_module_emit(m, &bytes, &size) == 0 && size > 0);
			tyg_module_free(m);
		}
		for (size_t i = 0; i < sizeof(bad)/sizeof(bad[0]); i++) {
			t.opt = bad[i];
			tyg_module *m = tyg_module_new(t, "limits.c");
			CHECK(m == NULL);
			tyg_module_free(m);
		}
	}
}

/* The value and section of a symbol in an ELF64 object: 1 when it has the symbol, defined. */
static int elf_symbol(const uint8_t *o, size_t size, const char *name, uint64_t *value, uint16_t *section) {
	uint64_t shoff;
	uint16_t shnum;
	if (size < 64) return 0;
	memcpy(&shoff, o + 40, 8);
	memcpy(&shnum, o + 60, 2);
	for (uint16_t i = 0; i < shnum; i++) {
		const uint8_t *sh = o + shoff + 64u*i;
		uint32_t type, link;
		uint64_t at, bytes, names;
		memcpy(&type, sh + 4, 4);
		if (type != 2) continue; /* SHT_SYMTAB */
		memcpy(&at, sh + 24, 8);
		memcpy(&bytes, sh + 32, 8);
		memcpy(&link, sh + 40, 4);
		memcpy(&names, o + shoff + 64u*link + 24, 8);
		for (uint64_t s = at; s < at + bytes; s += 24) {
			uint32_t n;
			memcpy(&n, o + s, 4);
			if (strcmp((const char *)o + names + n, name) != 0) continue;
			memcpy(section, o + s + 6, 2);
			memcpy(value, o + s + 8, 8);
			return *section != 0;
		}
	}
	return 0;
}

/* int64_t name(int64_t x) { return callee(x) + k; }, or x + k without a callee */
static int define_add(tyg_module *m, const char *name, const char *callee, int64_t k) {
	const tyg_type *i64 = tyg_type_scalar(m, TYG_I64);
	tyg_sig *sig = tyg_sig_new(m, i64, &i64, 1, 0);
	tyg_proc *p = tyg_proc_begin(m, tyg_symbol(m, name, TYG_SYM_FUNC | TYG_SYM_GLOBAL), sig);
	tyg_val v;
	CHECK(p != NULL);
	if (p == NULL) return 1;
	v = tyg_param(p, 0);
	if (callee != NULL) {
		tyg_arg a = tyg_arg_val(v);
		v = tyg_call(p, sig, tyg_direct(tyg_symbol(m, callee, TYG_SYM_FUNC | TYG_SYM_GLOBAL)), &a, 1, NULL, NULL);
	}
	tyg_ret(p, tyg_bin(p, TYG_ADD, v, tyg_iconst(p, TYG_I64, k)));
	return tyg_proc_end(p);
}

/* O3 lowers the procedures when the object is written: what tyg_proc_end promises must hold
 * before that, and the module must go on after it. */
static void o3_lifecycle(void) {
	const tyg_target t = {TYG_ARCH_X64, TYG_OS_LINUX, 0, TYG_DEBUG_DEFAULT, TYG_OUTPUT_OBJECT, 0, TYG_OPT_O3};
	const uint8_t *bytes = NULL;
	uint8_t *copy = NULL;
	size_t size = 0, first = 0;
	uint64_t at[3] = {0, 0, 0};
	uint16_t in[3] = {0, 0, 0};
	tyg_proc *p;
	tyg_module *m = tyg_module_new(t, "limits.c");
	CHECK(m != NULL);
	if (m == NULL) return;

	/* a caller before its callee, and an alias of a procedure that is still queued */
	CHECK(define_add(m, "caller", "callee", 1) == 0);
	CHECK(define_add(m, "callee", NULL, 2) == 0);
	CHECK(tyg_alias(m, tyg_symbol(m, "other", TYG_SYM_FUNC | TYG_SYM_GLOBAL), tyg_symbol(m, "callee", 0)) == 0);

	/* a duplicate and a frame past the limit fail at once; the frame's name can be used again */
	CHECK(define_add(m, "callee", NULL, 3) != 0);
	CHECK(has_text(tyg_error(m), "already defined"));
	tyg_error_clear(m);
	p = define_empty(m, "retried", 1);
	if (p != NULL) {
		tyg_local_new(p, (int64_t)1 << 31, 8);
		CHECK(tyg_proc_end(p) != 0);
		CHECK(has_text(tyg_error(m), "stack frame too large"));
	}
	tyg_error_clear(m);
	CHECK(define_add(m, "retried", NULL, 4) == 0);

	/* two emits give the same bytes */
	CHECK(tyg_module_emit(m, &bytes, &size) == 0 && size > 0);
	CHECK(elf_symbol(bytes, size, "callee", &at[0], &in[0]) && elf_symbol(bytes, size, "other", &at[1], &in[1]));
	CHECK(at[0] == at[1] && in[0] == in[1]);
	CHECK(elf_symbol(bytes, size, "caller", &at[2], &in[2]) && at[2] != at[0] && in[2] == in[0]);
	CHECK(elf_symbol(bytes, size, "retried", &at[2], &in[2]));
	first = size;
	copy = malloc(size);
	CHECK(copy != NULL);
	if (copy != NULL) memcpy(copy, bytes, size);
	CHECK(tyg_module_emit(m, &bytes, &size) == 0 && size == first);
	if (copy != NULL && size == first) CHECK(memcmp(copy, bytes, size) == 0);
	free(copy);

	/* a procedure after an emit joins the ones already written, and cannot replace one */
	CHECK(define_add(m, "callee", NULL, 5) != 0);
	CHECK(define_add(m, "late", "callee", 6) == 0);
	CHECK(tyg_module_emit(m, &bytes, &size) == 0 && size > first);
	CHECK(elf_symbol(bytes, size, "late", &at[2], &in[2]) && at[2] > at[0]);
	CHECK(elf_symbol(bytes, size, "callee", &at[1], &in[1]) && at[1] == at[0]);
	tyg_module_free(m);

	/* freed with procedures queued and no emit: a leak checker sees what is left */
	m = tyg_module_new(t, "limits.c");
	CHECK(m != NULL);
	if (m == NULL) return;
	CHECK(define_add(m, "caller", "callee", 1) == 0);
	CHECK(define_add(m, "callee", NULL, 2) == 0);
	tyg_module_free(m);
}

/* Inputs that O2 passes once took quadratic time for. Each takes well under a second, also with the
 * sanitizers, and took more than the bound then. */
enum { SLOW_SECONDS = 5 };

static tyg_proc *begin_i64(tyg_module *m, const char *name, int takes, const tyg_type *ret) {
	const tyg_type *i64 = tyg_type_scalar(m, TYG_I64);
	return tyg_proc_begin(m, tyg_symbol(m, name, TYG_SYM_FUNC | TYG_SYM_GLOBAL), tyg_sig_new(m, ret, &i64, takes, 0));
}

static const tyg_type *pair_of(tyg_module *m, tyg_scalar s) {
	tyg_field f[2];
	memset(f, 0, sizeof f);
	f[0].type = f[1].type = tyg_type_scalar(m, s);
	f[1].offset = 8;
	return tyg_type_record(m, 16, 8, f, 2);
}

/* n structs, each copied to the next: the last copy comes first, so what is known of the last
 * struct's fields goes back one copy at a time */
static int slow_copies(tyg_module *m, int n) {
	const tyg_type *i64 = tyg_type_scalar(m, TYG_I64);
	tyg_proc *p = begin_i64(m, "copies", 1, i64);
	tyg_local first = 0, last = 0;
	for (int i = 0; i < n; i++) {
		last = tyg_local_new(p, 16, 8);
		if (i == 0) first = last;
	}
	tyg_store(p, tyg_at_local(last, 0), tyg_iconst(p, TYG_I64, 0));
	for (tyg_local l = last; l > first; l--) tyg_copy(p, tyg_at_local(l, 0), tyg_at_local(l - 1, 0), 16);
	tyg_store(p, tyg_at_local(first, 0), tyg_param(p, 0));
	tyg_store(p, tyg_at_local(first, 8), tyg_iconst(p, TYG_I64, 1));
	tyg_ret(p, tyg_load(p, TYG_I64, tyg_at_local(first, 8)));
	return tyg_proc_end(p);
}

/* n calls that each pass a struct {double, double} of their own */
static int slow_float_args(tyg_module *m, int n) {
	const tyg_type *pair = pair_of(m, TYG_F64);
	tyg_sig *sig = tyg_sig_new(m, NULL, &pair, 1, 0);
	tyg_sym callee = tyg_symbol(m, "takes_floats", TYG_SYM_FUNC | TYG_SYM_GLOBAL);
	tyg_proc *p = begin_i64(m, "float_args", 0, NULL);
	tyg_val v = tyg_fconst(p, TYG_F64, 1.5);
	for (int i = 0; i < n; i++) {
		tyg_local l = tyg_local_new(p, 16, 8);
		tyg_arg arg = tyg_arg_mem(tyg_at_local(l, 0));
		tyg_store(p, tyg_at_local(l, 0), v);
		tyg_store(p, tyg_at_local(l, 8), v);
		tyg_call(p, sig, tyg_direct(callee), &arg, 1, NULL, NULL);
	}
	tyg_ret_void(p);
	return tyg_proc_end(p);
}

/* n loads of one global, each made stale by a call */
static int slow_loads(tyg_module *m, int n) {
	const tyg_type *i64 = tyg_type_scalar(m, TYG_I64);
	tyg_sig *sig = tyg_sig_new(m, NULL, &i64, 1, 0);
	tyg_sym callee = tyg_symbol(m, "takes_int", TYG_SYM_FUNC | TYG_SYM_GLOBAL);
	tyg_sym global = tyg_symbol(m, "global", TYG_SYM_GLOBAL);
	tyg_proc *p = begin_i64(m, "loads", 0, NULL);
	for (int i = 0; i < n; i++) {
		tyg_arg arg = tyg_arg_val(tyg_load(p, TYG_I64, tyg_at_sym(global, 0)));
		tyg_call(p, sig, tyg_direct(callee), &arg, 1, NULL, NULL);
	}
	tyg_ret_void(p);
	return tyg_proc_end(p);
}

/* n jumps back to a loop head that holds n source lines, which each jump could repeat */
static int slow_back_jumps(tyg_module *m, int n) {
	const tyg_type *i64 = tyg_type_scalar(m, TYG_I64);
	tyg_file file = tyg_debug_file(m, "limits.c");
	tyg_proc *p = begin_i64(m, "back_jumps", 1, i64);
	tyg_local l = tyg_local_new(p, 8, 8);
	tyg_block head = tyg_block_new(p), body = tyg_block_new(p), done = tyg_block_new(p);
	tyg_loc(p, file, 1, 1);
	tyg_store(p, tyg_at_local(l, 0), tyg_param(p, 0));
	tyg_jump(p, head);
	tyg_block_set(p, head);
	for (int i = 0; i < n; i++) tyg_loc(p, file, 2 + i%2, 1);
	tyg_branch(p, tyg_cmp(p, TYG_SGT, tyg_load(p, TYG_I64, tyg_at_local(l, 0)), tyg_iconst(p, TYG_I64, 0)), body, done);
	tyg_block_set(p, body);
	for (int i = 0; i < n; i++) {
		tyg_block back = tyg_block_new(p), next = tyg_block_new(p);
		tyg_loc(p, file, 10 + i, 1);
		tyg_branch(p, tyg_cmp(p, TYG_EQ, tyg_load(p, TYG_I64, tyg_at_local(l, 0)), tyg_iconst(p, TYG_I64, i + 5)), back, next);
		tyg_block_set(p, back);
		tyg_store(p, tyg_at_local(l, 0), tyg_iconst(p, TYG_I64, i));
		tyg_jump(p, head);
		tyg_block_set(p, next);
	}
	tyg_jump(p, done);
	tyg_block_set(p, done);
	tyg_ret(p, tyg_load(p, TYG_I64, tyg_at_local(l, 0)));
	return tyg_proc_end(p);
}

static void slow_inputs(void) {
	static const struct { const char *name; int (*build)(tyg_module *m, int n); int n; } inputs[] = {
		{"copies", slow_copies, 16000},
		{"float_args", slow_float_args, 40000},
		{"loads", slow_loads, 60000},
		{"back_jumps", slow_back_jumps, 10000},
	};
	for (int o = TYG_OPT_O2; o <= TYG_OPT_O3; o++) {
		tyg_target t = {TYG_ARCH_X64, TYG_OS_LINUX, 0, TYG_DEBUG_DEFAULT, TYG_OUTPUT_OBJECT, 0, TYG_OPT_O2};
		t.opt = (tyg_opt)o;
		for (size_t i = 0; i < sizeof(inputs)/sizeof(inputs[0]); i++) {
			const uint8_t *bytes = NULL;
			size_t size = 0;
			uint64_t value;
			uint16_t section;
			clock_t start = clock();
			tyg_module *m = tyg_module_new(t, "limits.c");
			CHECK(m != NULL);
			if (m == NULL) continue;
			CHECK(inputs[i].build(m, inputs[i].n) == 0);
			CHECK(tyg_module_emit(m, &bytes, &size) == 0 && size > 0);
			CHECK(tyg_error(m) == NULL);
			if (size > 0) CHECK(elf_symbol(bytes, size, inputs[i].name, &value, &section));
			tyg_module_free(m);
			if ((clock() - start)/CLOCKS_PER_SEC >= SLOW_SECONDS) {
				printf("FAIL %s:%d: %s at O%d took %d s or more\n", __FILE__, __LINE__, inputs[i].name, o, SLOW_SECONDS);
				failures++;
			}
		}
	}
}

/* A call through a variadic signature to a procedure of the module that is not variadic: O3 looks
 * at it when the object is written, after the memory it was built in was used again. */
static void o3_variadic_call(void) {
	static const tyg_arch archs[] = {TYG_ARCH_X64, TYG_ARCH_ARM64};
	for (int a = 0; a < 2; a++) for (int aggregate = 0; aggregate < 2; aggregate++) {
		const tyg_target t = {archs[a], TYG_OS_LINUX, 0, TYG_DEBUG_NONE, TYG_OUTPUT_OBJECT, 0, TYG_OPT_O3};
		const tyg_type *params[2];
		const uint8_t *bytes = NULL;
		size_t size = 0;
		uint64_t value;
		uint16_t section;
		tyg_arg args[2];
		tyg_module *m = tyg_module_new(t, "limits.c");
		CHECK(m != NULL);
		if (m == NULL) continue;
		params[0] = tyg_type_scalar(m, TYG_I64);
		params[1] = aggregate ? pair_of(m, TYG_I64) : params[0];
		tyg_sym callee = tyg_symbol(m, "callee", TYG_SYM_FUNC);
		tyg_proc *p = tyg_proc_begin(m, callee, tyg_sig_new(m, params[0], params, 2, 0));
		tyg_val b = tyg_param(p, 1);
		if (aggregate) b = tyg_load(p, TYG_I64, tyg_at_val(b, 8));
		tyg_ret(p, tyg_bin(p, TYG_ADD, tyg_param(p, 0), b));
		CHECK(tyg_proc_end(p) == 0);

		p = begin_i64(m, "caller", 1, params[0]);
		tyg_local l = tyg_local_new(p, 16, 8);
		tyg_store(p, tyg_at_local(l, 0), tyg_param(p, 0));
		tyg_store(p, tyg_at_local(l, 8), tyg_param(p, 0));
		args[0] = tyg_arg_val(tyg_param(p, 0));
		args[1] = aggregate ? tyg_arg_mem(tyg_at_local(l, 0)) : args[0];
		tyg_ret(p, tyg_call(p, tyg_sig_new(m, params[0], params, 1, TYG_SIG_VARIADIC), tyg_direct(callee), args, 2, &params[1], NULL));
		CHECK(tyg_proc_end(p) == 0);

		p = begin_i64(m, "later", 1, params[0]);
		b = tyg_param(p, 0);
		for (int i = 0; i < 200; i++) b = tyg_bin(p, TYG_MUL, b, tyg_bin(p, TYG_XOR, b, tyg_iconst(p, TYG_I64, i + 3)));
		tyg_ret(p, b);
		CHECK(tyg_proc_end(p) == 0);
		CHECK(tyg_module_emit(m, &bytes, &size) == 0 && size > 0);
		CHECK(tyg_error(m) == NULL);
		if (size > 0) CHECK(elf_symbol(bytes, size, "caller", &value, &section));
		tyg_module_free(m);
	}
}

/* usage: limits [object-path c-path]. The two paths are fresh files the write checks create and
 * remove; test/run.sh and test/run.bat pass names in their own build output directory. */
int main(int argc, char **argv) {
	null_module();
	null_args();
	data_zero_overflow();
	bss_sum();
	data_sum();
	ghost_section();
	macho_mod_funcs();
	opt_levels();
	o3_lifecycle();
	o3_variadic_call();
	slow_inputs();
	emit_while_open(TYG_OUTPUT_OBJECT);
	emit_while_open(TYG_OUTPUT_C);
	write_failures(TYG_OUTPUT_OBJECT, argc > 1 ? argv[1] : NULL);
	write_failures(TYG_OUTPUT_C, argc > 2 ? argv[2] : NULL);
	if (failures) { printf("limits: %d failures\n", failures); return 1; }
	printf("limits: ok\n");
	return 0;
}
