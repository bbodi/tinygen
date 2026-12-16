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
	emit_while_open(TYG_OUTPUT_OBJECT);
	emit_while_open(TYG_OUTPUT_C);
	write_failures(TYG_OUTPUT_OBJECT, argc > 1 ? argv[1] : NULL);
	write_failures(TYG_OUTPUT_C, argc > 2 ? argv[2] : NULL);
	if (failures) { printf("limits: %d failures\n", failures); return 1; }
	printf("limits: ok\n");
	return 0;
}
