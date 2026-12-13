/* Bad input to the public module calls: NULL modules, sizes past the limit, and a growth that
 * would overflow. Each must fail cleanly. Build with -fsanitize=address,undefined to catch a
 * hang or an overflow as well. */
#include "tinygen.h"
#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static tyg_module *new_module(tyg_os os) {
	tyg_target t = tyg_host_target();
	t.os = os;
	t.arch = TYG_ARCH_X64;
	return tyg_module_new(t, "limits.c");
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

int main(void) {
	null_module();
	null_args();
	data_zero_overflow();
	bss_sum();
	data_sum();
	ghost_section();
	macho_mod_funcs();
	if (failures) { printf("limits: %d failures\n", failures); return 1; }
	printf("limits: ok\n");
	return 0;
}
