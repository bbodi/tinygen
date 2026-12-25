/* What a target cannot do must fail with an error, not an assert or a broken object:
 * long double on arm64 Linux, thread local named sections off ELF, Mach-O section names
 * the format cannot hold, alignments and section counts past the object format's fields.
 * Also checks the Mach-O section type a named section gets, the order of Mach-O relocations
 * and how COFF commons align. */
#include "tinygen.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static tyg_module *new_module(tyg_arch arch, tyg_os os) {
	tyg_target t = tyg_host_target();
	t.arch = arch;
	t.os = os;
	return tyg_module_new(t, "unsupported.c");
}

static int error_has(tyg_module *m, char const *text) {
	return tyg_error(m) != NULL && strstr(tyg_error(m), text) != NULL;
}

/* A failed emit invalidates the previous output too. */
static int emit_ok(tyg_module *m, const uint8_t **bytes, size_t *size) {
	int ok = tyg_module_emit(m, bytes, size) == 0 && *bytes != NULL && *size > 0;
	CHECK(ok);
	return ok;
}

/* int f(void) { return 1; }, after a failed procedure, so the module still works */
static void define_ok_proc(tyg_module *m, char const *name) {
	const tyg_type *i32 = tyg_type_scalar(m, TYG_I32);
	tyg_proc *p = tyg_proc_begin(m, tyg_symbol(m, name, TYG_SYM_FUNC | TYG_SYM_GLOBAL), tyg_sig_new(m, i32, NULL, 0, 0));
	tyg_ret(p, tyg_iconst(p, TYG_I32, 1));
	CHECK(tyg_proc_end(p) == 0);
}

/* arm64 Linux has no long double: a signature, an operation or a call with one fails the
 * procedure with the reason; its layout still works, for records. */
static void long_double_arm64_linux(void) {
	tyg_module *m = new_module(TYG_ARCH_ARM64, TYG_OS_LINUX);
	const uint8_t *bytes = NULL;
	size_t size = 0;
	const tyg_type *ld = tyg_type_scalar(m, TYG_F80);
	CHECK(tyg_type_size(ld) == 16);

	/* long double id(long double x) { return x; } */
	tyg_sig *sig = tyg_sig_new(m, ld, &ld, 1, 0);
	tyg_proc *p = tyg_proc_begin(m, tyg_symbol(m, "ld_id", TYG_SYM_FUNC | TYG_SYM_GLOBAL), sig);
	CHECK(p != NULL);
	if (p) {
		tyg_ret_mem(p, tyg_at_val(tyg_param(p, 0), 0));
		CHECK(tyg_proc_end(p) != 0);
		CHECK(error_has(m, "binary128"));
	}
	tyg_error_clear(m);

	/* void add(void) { long double a = 0, b = 0; a = a + b; } */
	const tyg_type *void_t = NULL;
	p = tyg_proc_begin(m, tyg_symbol(m, "ld_add", TYG_SYM_FUNC | TYG_SYM_GLOBAL), tyg_sig_new(m, void_t, NULL, 0, 0));
	tyg_local a = tyg_local_typed(p, ld, 0), b = tyg_local_typed(p, ld, 0);
	tyg_ld_bin(p, TYG_FADD, tyg_at_local(a, 0), tyg_at_local(a, 0), tyg_at_local(b, 0));
	tyg_ret_void(p);
	CHECK(tyg_proc_end(p) != 0);
	CHECK(error_has(m, "binary128"));
	tyg_error_clear(m);

	/* void call(void) { long double x = 0; ld_ext(x); } */
	tyg_sig *ext_sig = tyg_sig_new(m, void_t, &ld, 1, 0);
	p = tyg_proc_begin(m, tyg_symbol(m, "ld_call", TYG_SYM_FUNC | TYG_SYM_GLOBAL), tyg_sig_new(m, void_t, NULL, 0, 0));
	tyg_local x = tyg_local_typed(p, ld, 0);
	tyg_arg arg = tyg_arg_mem(tyg_at_local(x, 0));
	tyg_call(p, ext_sig, tyg_direct(tyg_symbol(m, "ld_ext", TYG_SYM_FUNC)), &arg, 1, NULL, NULL);
	tyg_ret_void(p);
	CHECK(tyg_proc_end(p) != 0);
	CHECK(error_has(m, "binary128"));
	tyg_error_clear(m);

	/* the failures left the module usable */
	define_ok_proc(m, "ok");
	CHECK(tyg_module_emit(m, &bytes, &size) == 0 && size > 0);
	tyg_module_free(m);

	/* elsewhere the same signature works */
	m = new_module(TYG_ARCH_ARM64, TYG_OS_DARWIN);
	ld = tyg_type_scalar(m, TYG_F80);
	p = tyg_proc_begin(m, tyg_symbol(m, "ld_id", TYG_SYM_FUNC | TYG_SYM_GLOBAL), tyg_sig_new(m, ld, &ld, 1, 0));
	tyg_ret_mem(p, tyg_at_val(tyg_param(p, 0), 0));
	CHECK(tyg_proc_end(p) == 0);
	tyg_module_free(m);
}

static void named_sections(void) {
	static const int one = 1;
	tyg_os const oses[3] = {TYG_OS_LINUX, TYG_OS_WINDOWS, TYG_OS_DARWIN};
	for (int i = 0; i < 3; i++) {
		tyg_module *m = new_module(TYG_ARCH_X64, oses[i]);
		tyg_sym s = tyg_symbol(m, "t", TYG_SYM_GLOBAL);
		int r = tyg_data_named(m, s, oses[i] == TYG_OS_DARWIN ? "__DATA,tg_tls" : ".tg_tls", TYG_SECF_WRITE | TYG_SECF_TLS, &one, 4, 4);
		CHECK((r == 0) == (oses[i] == TYG_OS_LINUX)); /* thread local named sections: ELF only */
		if (r != 0) CHECK(error_has(m, "Linux"));
		/* a long name, and $ grouping on COFF */
		CHECK(tyg_data_named(m, tyg_symbol(m, "d", TYG_SYM_GLOBAL), oses[i] == TYG_OS_DARWIN ? "tg_long_name_16b" : ".CRT$XCU_long_name", 0, &one, 4, 4) == 0);
		const uint8_t *bytes = NULL;
		size_t size = 0;
		CHECK(tyg_module_emit(m, &bytes, &size) == 0);
		tyg_module_free(m);
	}

	/* Mach-O: "segment,section" or "section", each part 1 to 16 bytes */
	char const *const bad[5] = {"__DATA,", ",x", "__DATA,a,b", "__DATA,seventeen_bytes_x", "seventeen_bytes_x"};
	for (int i = 0; i < 5; i++) {
		tyg_module *m = new_module(TYG_ARCH_ARM64, TYG_OS_DARWIN);
		CHECK(tyg_data_named(m, tyg_symbol(m, "d", TYG_SYM_GLOBAL), bad[i], TYG_SECF_WRITE, &one, 4, 4) != 0);
		CHECK(error_has(m, "Mach-O"));
		tyg_proc *p = tyg_proc_begin(m, tyg_symbol(m, "f", TYG_SYM_FUNC | TYG_SYM_GLOBAL), tyg_sig_new(m, NULL, NULL, 0, 0));
		CHECK(tyg_proc_section(p, bad[i]) != 0);
		tyg_ret_void(p);
		CHECK(tyg_proc_end(p) == 0);
		tyg_module_free(m);
	}
}

/* The flags of the Mach-O section `sect`, or -1. */
static long macho_section_flags(const uint8_t *o, size_t size, char const *sect) {
	uint32_t ncmds, at = 32;
	memcpy(&ncmds, o + 16, 4);
	for (uint32_t c = 0; c < ncmds && at + 8 <= size; c++) {
		uint32_t cmd, cmdsize, nsects;
		memcpy(&cmd, o + at, 4);
		memcpy(&cmdsize, o + at + 4, 4);
		if (cmd == 0x19) { /* LC_SEGMENT_64 */
			memcpy(&nsects, o + at + 64, 4);
			for (uint32_t s = 0; s < nsects; s++) {
				const uint8_t *h = o + at + 72 + 80*s;
				if (strncmp((char const *)h, sect, 16) == 0) {
					uint32_t flags;
					memcpy(&flags, h + 64, 4);
					return (long)flags;
				}
			}
		}
		at += cmdsize;
	}
	return -1;
}

/* __mod_init_func is the Mach-O list of constructors, like ELF's .init_array */
static void macho_section_types(void) {
	tyg_module *m = new_module(TYG_ARCH_ARM64, TYG_OS_DARWIN);
	static const long long zero = 0;
	define_ok_proc(m, "ctor");
	tyg_sym p = tyg_symbol(m, "ctor_ptr", 0);
	CHECK(tyg_data_named(m, p, "__DATA,__mod_init_func", TYG_SECF_WRITE, &zero, 8, 8) == 0);
	CHECK(tyg_data_reloc(m, p, 0, 8, tyg_symbol(m, "ctor", 0), 0) == 0);
	CHECK(tyg_data_named(m, tyg_symbol(m, "z", TYG_SYM_GLOBAL), "tg_zero", TYG_SECF_WRITE | TYG_SECF_ZERO, NULL, 64, 16) == 0);
	const uint8_t *bytes = NULL;
	size_t size = 0;
	if (emit_ok(m, &bytes, &size)) {
		CHECK(macho_section_flags(bytes, size, "__mod_init_func") == 0x9);
		CHECK(macho_section_flags(bytes, size, "tg_zero") == 0x1); /* S_ZEROFILL */
	}
	tyg_module_free(m);
}

static uint32_t get_u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t get_u16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }

/* The n_desc of the Mach-O symbol `name`, or -1. */
static long macho_sym_desc(const uint8_t *o, size_t size, char const *name) {
	uint32_t ncmds = get_u32(o + 16), at = 32;
	for (uint32_t c = 0; c < ncmds && at + 8 <= size; c++) {
		if (get_u32(o + at) == 0x2) { /* LC_SYMTAB */
			uint32_t symoff = get_u32(o + at + 8), nsyms = get_u32(o + at + 12), stroff = get_u32(o + at + 16);
			for (uint32_t i = 0; i < nsyms; i++) {
				const uint8_t *n = o + symoff + 16*i;
				if (strcmp((char const *)o + stroff + get_u32(n), name) == 0) return get_u16(n + 6);
			}
		}
		at += get_u32(o + at + 4);
	}
	return -1;
}

/* A Mach-O common symbol keeps log2 of its alignment in 4 bits of n_desc: 2^15 at most. */
static void macho_common_align(void) {
	tyg_module *m = new_module(TYG_ARCH_ARM64, TYG_OS_DARWIN);
	CHECK(tyg_common(m, tyg_symbol(m, "c64k", TYG_SYM_GLOBAL), 8, 65536) != 0);
	CHECK(error_has(m, "32768"));
	tyg_error_clear(m);
	CHECK(tyg_common(m, tyg_symbol(m, "c32k", TYG_SYM_GLOBAL), 8, 32768) == 0);
	const uint8_t *bytes = NULL;
	size_t size = 0;
	if (emit_ok(m, &bytes, &size)) {
		CHECK(macho_sym_desc(bytes, size, "_c32k") == 0x0f00);
		CHECK(macho_sym_desc(bytes, size, "_c64k") == -1);
	}
	tyg_module_free(m);
}

/* n_sect is one byte. A module holds 249 named sections at most; with __text that fits,
 * and the fixed data, zerofill and thread local sections push it past 255, which fails cleanly. */
static void macho_section_count(void) {
	static const int one = 1;
	for (int more = 0; more <= 1; more++) {
		tyg_module *m = new_module(TYG_ARCH_X64, TYG_OS_DARWIN);
		define_ok_proc(m, "f");
		for (int i = 0; i < 249; i++) {
			char sym[16], sect[32];
			snprintf(sym, sizeof(sym), "d%d", i);
			snprintf(sect, sizeof(sect), "__DATA,tg_%d", i);
			CHECK(tyg_data_named(m, tyg_symbol(m, sym, TYG_SYM_GLOBAL), sect, TYG_SECF_WRITE, &one, 4, 4) == 0);
		}
		if (more) {
			CHECK(tyg_data(m, tyg_symbol(m, "r", TYG_SYM_GLOBAL), TYG_SECTION_RODATA, &one, 4, 4) == 0);
			CHECK(tyg_data(m, tyg_symbol(m, "w", TYG_SYM_GLOBAL), TYG_SECTION_DATA, &one, 4, 4) == 0);
			CHECK(tyg_data(m, tyg_symbol(m, "z", TYG_SYM_GLOBAL), TYG_SECTION_BSS, NULL, 4, 4) == 0);
			CHECK(tyg_data(m, tyg_symbol(m, "t", TYG_SYM_GLOBAL), TYG_SECTION_TDATA, &one, 4, 4) == 0);
			CHECK(tyg_data(m, tyg_symbol(m, "tz", TYG_SYM_GLOBAL), TYG_SECTION_TBSS, NULL, 4, 4) == 0);
		}
		const uint8_t *bytes = NULL;
		size_t size = 0;
		int r = tyg_module_emit(m, &bytes, &size);
		if (!more) CHECK(r == 0);
		else CHECK(r != 0 && error_has(m, "255"));
		tyg_module_free(m);
	}
}

/* The header of the Mach-O section `sect`, or NULL. */
static const uint8_t *macho_section(const uint8_t *o, char const *sect) {
	uint32_t ncmds = get_u32(o + 16), at = 32;
	for (uint32_t c = 0; c < ncmds; c++) {
		if (get_u32(o + at) == 0x19) { /* LC_SEGMENT_64 */
			uint32_t nsects = get_u32(o + at + 64);
			for (uint32_t s = 0; s < nsects; s++) {
				const uint8_t *h = o + at + 72 + 80*s;
				if (strncmp((char const *)h, sect, 16) == 0) return h;
			}
		}
		at += get_u32(o + at + 4);
	}
	return NULL;
}

/* The name of the Mach-O symbol number `index`. */
static char const *macho_sym_name(const uint8_t *o, uint32_t index) {
	uint32_t ncmds = get_u32(o + 16), at = 32;
	for (uint32_t c = 0; c < ncmds; c++) {
		if (get_u32(o + at) == 0x2) /* LC_SYMTAB */
			return (char const *)o + get_u32(o + at + 16) + get_u32(o + get_u32(o + at + 8) + 16*index);
		at += get_u32(o + at + 4);
	}
	return "";
}

/* Are the relocations of `sect` exactly these offsets and target symbols, in this order? */
static int macho_relocs_are(const uint8_t *o, char const *sect, int n, int const *offsets, char const *const *names) {
	const uint8_t *h = macho_section(o, sect);
	if (h == NULL || get_u32(h + 60) != (uint32_t)n) return 0;
	for (int i = 0; i < n; i++) {
		const uint8_t *r = o + get_u32(h + 56) + 8*i;
		if (get_u32(r) != (uint32_t)offsets[i]) return 0;
		if (strcmp(macho_sym_name(o, get_u32(r + 4) & 0xffffff), names[i]) != 0) return 0;
	}
	return 1;
}

/* 32 zero bytes in the section `sect`, or in __data when it is NULL, with four pointers stored in the order given */
static void define_ptrs(tyg_module *m, char const *name, char const *sect, int const *offsets, char const *const *targets) {
	static const long long zero[4] = {0};
	tyg_sym s = tyg_symbol(m, name, TYG_SYM_GLOBAL);
	if (sect) CHECK(tyg_data_named(m, s, sect, TYG_SECF_WRITE, zero, 32, 8) == 0);
	else CHECK(tyg_data(m, s, TYG_SECTION_DATA, zero, 32, 8) == 0);
	for (int i = 0; i < 4; i++) {
		tyg_sym t = tyg_symbol(m, targets[i], TYG_SYM_GLOBAL | TYG_SYM_FOREIGN);
		CHECK(tyg_data_reloc(m, s, offsets[i], 8, t, 0) == 0);
	}
}

/* Mach-O relocations go out by descending address, and those of one address in the order they
 * were made. Apple's ld-prime asserts on an ARM64 PAGE21 that comes before its PAGEOFF12. */
static void macho_reloc_order(tyg_arch arch) {
	static char const *const abcd[4] = {"sym_a", "sym_b", "sym_c", "sym_d"};
	static char const *const bacd[4] = {"sym_b", "sym_a", "sym_c", "sym_d"};
	static int const mixed[4] = {16, 0, 24, 8}, falling[4] = {24, 16, 8, 0};
	static int const twice[4] = {16, 8, 8, 0}, twice_mixed[4] = {8, 16, 8, 0}, twice_rising[4] = {0, 8, 8, 16};
	static char const *const dbca[4] = {"sym_d", "sym_b", "sym_c", "sym_a"};
	static char const *const u_abcd[4] = {"_sym_a", "_sym_b", "_sym_c", "_sym_d"};
	static char const *const u_cadb[4] = {"_sym_c", "_sym_a", "_sym_d", "_sym_b"};
	static const int one = 1;
	tyg_target target = tyg_host_target();
	target.arch = arch;
	target.os = TYG_OS_DARWIN;
	target.pic = 1;
	target.debug_info = TYG_DEBUG_DWARF;
	tyg_module *m = tyg_module_new(target, "relocs.c");
	tyg_file file = tyg_debug_file(m, "relocs.c");
	const tyg_type *i32 = tyg_type_scalar(m, TYG_I32);
	const tyg_type *int_dt = tyg_type_base(m, "int", 4, TYG_DT_SIGNED);
	const tyg_type *fn_dt = tyg_type_func(m, int_dt, NULL, 0, 0);
	tyg_sig *sig = tyg_sig_new(m, i32, NULL, 0, 0);

	tyg_sym syms[4];
	syms[0] = tyg_symbol(m, "local_data", 0);
	syms[1] = tyg_symbol(m, "ext_a", TYG_SYM_GLOBAL | TYG_SYM_FOREIGN);
	syms[2] = tyg_symbol(m, "ext_b", TYG_SYM_GLOBAL | TYG_SYM_FOREIGN);
	syms[3] = tyg_symbol(m, "tls", TYG_SYM_GLOBAL | TYG_SYM_TLS);
	CHECK(tyg_data(m, syms[0], TYG_SECTION_DATA, &one, 4, 4) == 0);
	CHECK(tyg_data(m, syms[3], TYG_SECTION_TDATA, &one, 4, 4) == 0);
	CHECK(tyg_debug_global(m, "local_data", int_dt, syms[0], file, 1) == 0);

	/* int f(void) { return local_data + ext_a + ext_b + tls + callee(); }, and g the same */
	for (int i = 0; i < 2; i++) {
		char const *name = i ? "g" : "f";
		tyg_proc *p = tyg_proc_begin(m, tyg_symbol(m, name, TYG_SYM_FUNC | TYG_SYM_GLOBAL), sig);
		tyg_debug_proc(p, name, fn_dt, file, 2 + i);
		tyg_loc(p, file, 2 + i, 1);
		tyg_val sum = tyg_iconst(p, TYG_I32, 0);
		for (int k = 0; k < 4; k++) sum = tyg_bin(p, TYG_ADD, sum, tyg_load(p, TYG_I32, tyg_at_sym(syms[k], 0)));
		tyg_val c = tyg_call(p, sig, tyg_direct(tyg_symbol(m, "callee", TYG_SYM_FUNC)), NULL, 0, NULL, NULL);
		tyg_ret(p, tyg_bin(p, TYG_ADD, sum, c));
		CHECK(tyg_proc_end(p) == 0);
	}
	/* code in a second section, so there is a __debug_ranges too */
	tyg_proc *p = tyg_proc_begin(m, tyg_symbol(m, "h", TYG_SYM_FUNC | TYG_SYM_GLOBAL), sig);
	CHECK(tyg_proc_section(p, "tg_code") == 0);
	tyg_debug_proc(p, "h", fn_dt, file, 4);
	tyg_loc(p, file, 4, 1);
	tyg_ret(p, tyg_iconst(p, TYG_I32, 1));
	CHECK(tyg_proc_end(p) == 0);

	/* one section each, so each keeps its own order on the way in */
	define_ptrs(m, "mixed", "__DATA,tg_mixed", mixed, abcd);
	define_ptrs(m, "falling", "__DATA,tg_falling", falling, abcd);
	define_ptrs(m, "twice", "__DATA,tg_twice", twice, abcd);
	define_ptrs(m, "twice_mixed", "__DATA,tg_twice_mixed", twice_mixed, bacd);
	define_ptrs(m, "twice_rising", "__DATA,tg_twice_rising", twice_rising, dbca); /* a plain reversal would swap b and c */
	define_ptrs(m, "plain", NULL, mixed, abcd); /* __data */

	/* Two scrambled passes over 32 slots, with a distinct symbol for each relocation. */
	static const uint64_t zeros[32] = {0};
	tyg_sym pairs = tyg_symbol(m, "pairs", TYG_SYM_GLOBAL);
	CHECK(tyg_data_named(m, pairs, "__DATA,tg_pairs", TYG_SECF_WRITE, zeros, sizeof(zeros), 8) == 0);
	char names[64][20];
	int offsets[64];
	char const *expected[64];
	for (int i = 0; i < 64; i++) {
		int slot = (13 * i) % 32;
		snprintf(names[i], sizeof(names[i]), "_pair_%02d", i);
		tyg_sym t = tyg_symbol(m, names[i] + 1, TYG_SYM_GLOBAL | TYG_SYM_FOREIGN);
		CHECK(tyg_data_reloc(m, pairs, 8 * slot, 8, t, 0) == 0);
		offsets[i] = 8 * (31 - i / 2);
		expected[2 * (31 - slot) + i / 32] = names[i];
	}

	const uint8_t *o = NULL;
	size_t size = 0;
	if (!emit_ok(m, &o, &size)) { tyg_module_free(m); return; }

	/* every section; the ones listed must have two relocations or more, or they show no order */
	static char const *const wanted[6] = {"__text", "__data", "__thread_vars", "__compact_unwind",
		"__debug_info", "__debug_line"};
	for (int i = 0; i < 6; i++) {
		const uint8_t *h = macho_section(o, wanted[i]);
		CHECK(h != NULL && get_u32(h + 60) >= 2);
		if (h == NULL || get_u32(h + 60) < 2) printf("  in %s\n", wanted[i]);
	}
	uint32_t ncmds = get_u32(o + 16), at = 32;
	for (uint32_t c = 0; c < ncmds; c++) {
		uint32_t nsects = get_u32(o + at) == 0x19 ? get_u32(o + at + 64) : 0; /* LC_SEGMENT_64 */
		for (uint32_t s = 0; s < nsects; s++) {
			const uint8_t *h = o + at + 72 + 80*s;
			const uint8_t *r = o + get_u32(h + 56);
			uint32_t n = get_u32(h + 60);
			int text = strncmp((char const *)h, "__text", 16) == 0, ordered = 1;
			for (uint32_t k = 1; k < n; k++) {
				uint32_t prev = get_u32(r + 8*(k - 1)), cur = get_u32(r + 8*k);
				if (prev < cur || (text && prev == cur)) ordered = 0;
			}
			CHECK(ordered);
			if (!ordered) printf("  in %.16s\n", (char const *)h);
		}
		at += get_u32(o + at + 4);
	}

	CHECK(macho_relocs_are(o, "tg_mixed", 4, falling, u_cadb));
	CHECK(macho_relocs_are(o, "tg_falling", 4, falling, u_abcd));
	CHECK(macho_relocs_are(o, "tg_twice", 4, twice, u_abcd));
	CHECK(macho_relocs_are(o, "tg_twice_mixed", 4, twice, u_abcd));
	CHECK(macho_relocs_are(o, "tg_twice_rising", 4, twice, u_abcd));
	CHECK(macho_relocs_are(o, "tg_pairs", 64, offsets, expected));

	const uint8_t *text = macho_section(o, "__text");
	if (arch == TYG_ARCH_ARM64 && text != NULL) {
		/* PAGE21, GOT_LOAD_PAGE21 and TLVP_LOAD_PAGE21 are 3, 5 and 8; each one's PAGEOFF12 is the
		 * next number, for the next instruction, and must be the entry before it */
		const uint8_t *r = o + get_u32(text + 56);
		uint32_t n = get_u32(text + 60);
		int pages[16] = {0};
		for (uint32_t k = 0; k < n; k++) {
			uint32_t info = get_u32(r + 8*k + 4), type = info >> 28;
			pages[type]++;
			if (type != 3 && type != 5 && type != 8) continue;
			CHECK(k > 0);
			if (k == 0) continue;
			uint32_t low = get_u32(r + 8*k - 4);
			CHECK(low >> 28 == type + 1 && (low & 0xffffff) == (info & 0xffffff));
			CHECK(get_u32(r + 8*k - 8) == get_u32(r + 8*k) + 4);
		}
		/* in both f and g */
		CHECK(pages[2] == 2); /* BRANCH26 */
		CHECK(pages[3] == 2 && pages[4] == 2);
		CHECK(pages[5] == 4 && pages[6] == 4);
		CHECK(pages[8] == 2 && pages[9] == 2);
	}
	tyg_module_free(m);
}

/* The COFF section `name` header, or NULL; COFF symbol `name` (8 bytes or less), or NULL. */
static const uint8_t *coff_section(const uint8_t *o, char const *name) {
	uint16_t nsec = get_u16(o + 2);
	const uint8_t *h = o + 20 + get_u16(o + 16);
	for (uint16_t i = 0; i < nsec; i++, h += 40) if (strncmp((char const *)h, name, 8) == 0) return h;
	return NULL;
}
static const uint8_t *coff_symbol(const uint8_t *o, char const *name) {
	uint32_t symptr = get_u32(o + 8), nsyms = get_u32(o + 12);
	for (uint32_t i = 0; i < nsyms; i += 1 + o[symptr + 18*i + 17]) {
		const uint8_t *s = o + symptr + 18*i;
		if (get_u32(s) != 0 && strncmp((char const *)s, name, 8) == 0) return s;
	}
	return NULL;
}
static int has_bytes(const uint8_t *o, size_t size, char const *text) {
	size_t n = strlen(text);
	for (size_t i = 0; i + n <= size; i++) if (memcmp(o + i, text, n) == 0) return 1;
	return 0;
}

/* FOREIGN still permits a local definition that replaces the published prototype. */
static void c_foreign_definition(void) {
	tyg_module *m = tyg_module_new(tyg_c_target(), "unsupported.c");
	const tyg_type *i64 = tyg_type_scalar(m, TYG_I64), *ptr = tyg_type_ptr(m);
	tyg_sig *integer = tyg_sig_new(m, i64, &i64, 1, 0);
	tyg_sig *pointer = tyg_sig_new(m, i64, &ptr, 1, 0);
	tyg_sym f = tyg_symbol(m, "f", TYG_SYM_FUNC | TYG_SYM_GLOBAL | TYG_SYM_FOREIGN);
	tyg_sym g = tyg_symbol(m, "g", TYG_SYM_FUNC | TYG_SYM_GLOBAL);
	const uint8_t *bytes = NULL;
	size_t size = 0;
	CHECK(tyg_symbol_prototype(m, f, integer) == 0);
	tyg_proc *p = tyg_proc_begin(m, g, integer);
	tyg_arg arg = tyg_arg_val(tyg_param(p, 0));
	tyg_ret(p, tyg_call(p, integer, tyg_direct(f), &arg, 1, NULL, NULL));
	CHECK(tyg_proc_end(p) == 0);
	if (emit_ok(m, &bytes, &size)) {
		CHECK(has_bytes(bytes, size, "int64_t f(int64_t);"));
		CHECK(has_bytes(bytes, size, "(uint64_t)f((int64_t)"));
	}
	p = tyg_proc_begin(m, f, pointer);
	tyg_ret(p, tyg_iconst(p, TYG_I64, 1));
	CHECK(tyg_proc_end(p) == 0);
	if (emit_ok(m, &bytes, &size)) {
		CHECK(has_bytes(bytes, size, "int64_t f(void *);"));
		CHECK(has_bytes(bytes, size, "int64_t f(void *p0) {"));
		CHECK(has_bytes(bytes, size, "((int64_t (*)(int64_t))TYG_FN_ADDR((uintptr_t)&f))((int64_t)"));
	}
	tyg_module_free(m);
}

/* An emitted alias still inherits its target's signature only until it has its own. */
static void c_alias_calls(void) {
	tyg_module *m = tyg_module_new(tyg_c_target(), "unsupported.c");
	tyg_sig *integer = tyg_sig_new(m, tyg_type_scalar(m, TYG_I32), NULL, 0, 0);
	tyg_sig *nothing = tyg_sig_new(m, NULL, NULL, 0, 0);
	tyg_sym a = tyg_symbol(m, "a", TYG_SYM_FUNC | TYG_SYM_GLOBAL);
	const uint8_t *bytes = NULL;
	size_t size = 0;
	define_ok_proc(m, "t");
	CHECK(tyg_alias(m, a, tyg_symbol(m, "t", 0)) == 0);
	if (emit_ok(m, &bytes, &size)) {
		CHECK(has_bytes(bytes, size, "int32_t a(void) TYG_ALIAS(\"t\");"));
	}
	tyg_proc *p = tyg_proc_begin(m, tyg_symbol(m, "g", TYG_SYM_FUNC | TYG_SYM_GLOBAL), nothing);
	tyg_call(p, nothing, tyg_direct(a), NULL, 0, NULL, NULL);
	tyg_call(p, integer, tyg_direct(a), NULL, 0, NULL, NULL);
	tyg_ret_void(p);
	CHECK(tyg_proc_end(p) == 0);
	if (emit_ok(m, &bytes, &size)) {
		CHECK(has_bytes(bytes, size, "void a(void) TYG_ALIAS(\"t\");"));
		CHECK(has_bytes(bytes, size, "\ta();"));
		CHECK(has_bytes(bytes, size, "(uint32_t)((int32_t (*)(void))TYG_FN_ADDR((uintptr_t)&a))();"));
	}
	tyg_module_free(m);
}

static void c_alias_cycle(void) {
	tyg_module *m = tyg_module_new(tyg_c_target(), "unsupported.c");
	tyg_sig *nothing = tyg_sig_new(m, NULL, NULL, 0, 0);
	tyg_sym a = tyg_symbol(m, "a", TYG_SYM_FUNC | TYG_SYM_FOREIGN);
	tyg_sym b = tyg_symbol(m, "b", TYG_SYM_FUNC);
	const uint8_t *bytes = NULL;
	size_t size = 0;
	CHECK(tyg_alias(m, a, b) == 0);
	CHECK(tyg_alias(m, b, a) == 0);
	tyg_proc *p = tyg_proc_begin(m, tyg_symbol(m, "g", TYG_SYM_FUNC | TYG_SYM_GLOBAL), nothing);
	tyg_call(p, nothing, tyg_direct(a), NULL, 0, NULL, NULL);
	tyg_ret_void(p);
	CHECK(tyg_proc_end(p) == 0 && tyg_error(m) == NULL);
	CHECK(tyg_module_emit(m, &bytes, &size) != 0 && error_has(m, "no defined target"));
	tyg_module_free(m);
}

/* Inference waits for proc_end, so the first explicit prototype here wins. */
static void c_mid_body_prototype(void) {
	tyg_module *m = tyg_module_new(tyg_c_target(), "unsupported.c");
	tyg_sig *integer = tyg_sig_new(m, tyg_type_scalar(m, TYG_I32), NULL, 0, 0);
	tyg_sig *nothing = tyg_sig_new(m, NULL, NULL, 0, 0);
	tyg_sym f = tyg_symbol(m, "f", TYG_SYM_FUNC | TYG_SYM_GLOBAL);
	tyg_sym prior = tyg_symbol(m, "prior", TYG_SYM_FUNC);
	const uint8_t *bytes = NULL;
	size_t size = 0;
	CHECK(tyg_symbol_prototype(m, prior, integer) == 0);
	tyg_proc *p = tyg_proc_begin(m, tyg_symbol(m, "g", TYG_SYM_FUNC | TYG_SYM_GLOBAL), nothing);
	tyg_call(p, integer, tyg_direct(f), NULL, 0, NULL, NULL);
	CHECK(tyg_symbol_prototype(m, f, nothing) == 0);
	CHECK(tyg_symbol_prototype(m, f, integer) == 0);
	tyg_call(p, nothing, tyg_direct(prior), NULL, 0, NULL, NULL);
	tyg_ret_void(p);
	CHECK(tyg_proc_end(p) == 0);
	if (emit_ok(m, &bytes, &size)) {
		CHECK(has_bytes(bytes, size, "int32_t prior(void);"));
		CHECK(has_bytes(bytes, size, "((void (*)(void))TYG_FN_ADDR((uintptr_t)&prior))();"));
		CHECK(has_bytes(bytes, size, "void f(void);"));
		CHECK(has_bytes(bytes, size, "(uint32_t)((int32_t (*)(void))TYG_FN_ADDR((uintptr_t)&f))();"));
	}
	define_ok_proc(m, "f");
	if (emit_ok(m, &bytes, &size)) {
		CHECK(has_bytes(bytes, size, "int32_t f(void);"));
		CHECK(has_bytes(bytes, size, "(uint32_t)f();"));
	}
	tyg_module_free(m);
}

/* A rejected definition must leave both its own prototype and its callees' alone. */
static void rejected_c_procs(void) {
	tyg_module *m = tyg_module_new(tyg_c_target(), "unsupported.c");
	tyg_sig *integer = tyg_sig_new(m, tyg_type_scalar(m, TYG_I32), NULL, 0, 0);
	tyg_sig *nothing = tyg_sig_new(m, NULL, NULL, 0, 0);
	tyg_sym f = tyg_symbol(m, "f", TYG_SYM_FUNC | TYG_SYM_GLOBAL);
	tyg_sym retry = tyg_symbol(m, "retry", TYG_SYM_FUNC | TYG_SYM_GLOBAL);
	tyg_sym ext = tyg_symbol(m, "ext", TYG_SYM_FUNC);
	const uint8_t *bytes = NULL;
	size_t size = 0, saved = 0;
	define_ok_proc(m, "f");
	CHECK(tyg_symbol_prototype(m, retry, integer) == 0);
	if (!emit_ok(m, &bytes, &saved)) {
		tyg_module_free(m);
		return;
	}
	CHECK(has_bytes(bytes, saved, "int32_t f(void);"));
	CHECK(has_bytes(bytes, saved, "int32_t retry(void);"));
	uint8_t *copy = malloc(saved);
	CHECK(copy != NULL);
	if (!copy) {
		tyg_module_free(m);
		return;
	}
	memcpy(copy, bytes, saved);

	tyg_proc *p = tyg_proc_begin(m, f, nothing);
	CHECK(p != NULL);
	tyg_ret_void(p);
	CHECK(tyg_proc_end(p) != 0 && error_has(m, "already defined"));
	tyg_error_clear(m);
	if (emit_ok(m, &bytes, &size)) CHECK(size == saved && memcmp(copy, bytes, size) == 0);

	tyg_field field = {tyg_type_scalar(m, TYG_I32), 0};
	const tyg_type *record = tyg_type_record(m, 4, 4, &field, 1);
	tyg_sig *with_record = tyg_sig_new(m, NULL, &record, 1, 0);
	for (int i = 0; i < 4; i++) {
		p = tyg_proc_begin(m, retry, i == 3 ? with_record : nothing);
		CHECK(p != NULL);
		tyg_call(p, integer, tyg_direct(ext), NULL, 0, NULL, NULL);
		if (i == 0) {
			tyg_proc_abort(p);
			CHECK(tyg_error(m) == NULL);
		} else if (i == 1) {
			tyg_ret(p, 0);
			CHECK(tyg_proc_end(p) != 0 && error_has(m, "tyg_ret: invalid value"));
		} else {
			tyg_intrin(p, TYG_STACK_RESTORE, tyg_intrin(p, TYG_STACK_POINTER, 0));
			tyg_ret_void(p);
			CHECK(tyg_proc_end(p) != 0 && error_has(m, "stack save and restore"));
		}
		tyg_error_clear(m);
		if (emit_ok(m, &bytes, &size)) {
			CHECK(size == saved && memcmp(copy, bytes, size) == 0);
			CHECK(has_bytes(bytes, size, "int32_t retry(void);"));
			CHECK(!has_bytes(bytes, size, "int32_t ext(void);"));
		}
	}
	free(copy);
	CHECK(tyg_type_name(m, record, "Unused", NULL) == 0);

	/* A definition supersedes a prototype, but the first accepted call wins for ext. */
	tyg_sym later = tyg_symbol(m, "later", TYG_SYM_FUNC | TYG_SYM_GLOBAL);
	tyg_sig *wide = tyg_sig_new(m, tyg_type_scalar(m, TYG_I64), NULL, 0, 0);
	p = tyg_proc_begin(m, retry, nothing);
	tyg_call(p, wide, tyg_direct(ext), NULL, 0, NULL, NULL);
	tyg_call(p, integer, tyg_direct(ext), NULL, 0, NULL, NULL);
	tyg_if(p, tyg_call(p, integer, tyg_direct(later), NULL, 0, NULL, NULL));
	tyg_call(p, nothing, tyg_direct(retry), NULL, 0, NULL, NULL);
	tyg_call(p, integer, tyg_direct(retry), NULL, 0, NULL, NULL);
	tyg_endif(p);
	tyg_ret_void(p);
	CHECK(tyg_proc_end(p) == 0);
	CHECK(tyg_symbol_prototype(m, ext, integer) == 0);
	define_ok_proc(m, "later");
	if (emit_ok(m, &bytes, &size)) {
		CHECK(has_bytes(bytes, size, "void retry(void);"));
		CHECK(has_bytes(bytes, size, "void retry(void) {"));
		CHECK(has_bytes(bytes, size, "int64_t ext(void);"));
		CHECK(has_bytes(bytes, size, "(uint64_t)ext();"));
		CHECK(has_bytes(bytes, size, "(uint32_t)((int32_t (*)(void))TYG_FN_ADDR((uintptr_t)&ext))();"));
		CHECK(has_bytes(bytes, size, "later()"));
		CHECK(has_bytes(bytes, size, "\tretry();"));
		CHECK(has_bytes(bytes, size, "(uint32_t)((int32_t (*)(void))TYG_FN_ADDR((uintptr_t)&retry))();"));
	}
	tyg_module_free(m);
}

static void wrong_sig_owner(tyg_output output) {
	tyg_module *m = output == TYG_OUTPUT_C ? tyg_module_new(tyg_c_target(), "unsupported.c")
	                                      : new_module(TYG_ARCH_X64, TYG_OS_LINUX);
	tyg_module *other = new_module(TYG_ARCH_X64, TYG_OS_WINDOWS);
	tyg_sig *wrong = tyg_sig_new(other, tyg_type_scalar(other, TYG_I32), NULL, 0, 0);
	const tyg_type *ptr = tyg_type_ptr(m);
	tyg_sig *local = tyg_sig_new(m, NULL, &ptr, 1, 0);
	tyg_sig *valid = tyg_sig_new(m, NULL, NULL, 0, 0);
	tyg_sym f = tyg_symbol(m, "f", TYG_SYM_FUNC | TYG_SYM_GLOBAL);
	tyg_sym ext = tyg_symbol(m, "ext", TYG_SYM_FUNC | TYG_SYM_GLOBAL);
	const uint8_t *bytes = NULL;
	size_t size = 0;
	tyg_proc *p = tyg_proc_begin(m, f, wrong);
	CHECK(p == NULL && error_has(m, "tyg_proc_begin") && error_has(m, "signature"));
	if (p) tyg_proc_abort(p);
	tyg_error_clear(m);
	for (int i = 0; i < 2; i++) {
		tyg_sym caller = tyg_symbol(m, i ? "indirect" : "direct", TYG_SYM_FUNC | TYG_SYM_GLOBAL);
		p = tyg_proc_begin(m, caller, local);
		CHECK(p != NULL);
		tyg_callee target = i ? tyg_indirect(tyg_param(p, 0)) : tyg_direct(ext);
		tyg_call(p, wrong, target, NULL, 0, NULL, NULL);
		tyg_ret_void(p);
		CHECK(tyg_error(m) == NULL);
		CHECK(tyg_proc_end(p) != 0 && error_has(m, "tyg_call") && error_has(m, "signature"));
		tyg_error_clear(m);

		p = tyg_proc_begin(m, caller, local);
		CHECK(p != NULL);
		target = i ? tyg_indirect(tyg_param(p, 0)) : tyg_direct(ext);
		tyg_call(p, valid, target, NULL, 0, NULL, NULL);
		tyg_ret_void(p);
		CHECK(tyg_proc_end(p) == 0);
	}
	CHECK(tyg_error(other) == NULL);
	define_ok_proc(m, "f");
	if (emit_ok(m, &bytes, &size) && output == TYG_OUTPUT_C) {
		CHECK(has_bytes(bytes, size, "int32_t f(void);"));
		CHECK(has_bytes(bytes, size, "void ext(void);"));
		CHECK(!has_bytes(bytes, size, "int32_t ext(void);"));
	}
	tyg_module_free(other);
	tyg_module_free(m);
}

/* A COFF section header holds alignments up to 8192 bytes; more fails, and leaves no section. */
static void coff_align_limit(void) {
	tyg_module *m = new_module(TYG_ARCH_X64, TYG_OS_WINDOWS);
	CHECK(tyg_data(m, tyg_symbol(m, "b16k", TYG_SYM_GLOBAL), TYG_SECTION_BSS, NULL, 4, 16384) != 0);
	CHECK(error_has(m, "8192"));
	tyg_error_clear(m);
	CHECK(tyg_data_named(m, tyg_symbol(m, "n16k", TYG_SYM_GLOBAL), ".tg16k", TYG_SECF_WRITE | TYG_SECF_ZERO, NULL, 4, 16384) != 0);
	CHECK(error_has(m, "8192"));
	tyg_error_clear(m);
	CHECK(tyg_common(m, tyg_symbol(m, "c16k", TYG_SYM_GLOBAL), 4, 16384) != 0);
	CHECK(error_has(m, "8192"));
	tyg_error_clear(m);
	CHECK(tyg_data(m, tyg_symbol(m, "b8k", TYG_SYM_GLOBAL), TYG_SECTION_BSS, NULL, 4, 8192) == 0);
	CHECK(tyg_data_named(m, tyg_symbol(m, "n8k", TYG_SYM_GLOBAL), ".tg8k", TYG_SECF_WRITE | TYG_SECF_ZERO, NULL, 4, 8192) == 0);
	CHECK(tyg_common(m, tyg_symbol(m, "c8k", TYG_SYM_GLOBAL), 4, 8192) == 0);
	const uint8_t *bytes = NULL;
	size_t size = 0;
	if (emit_ok(m, &bytes, &size)) {
		const uint8_t *bss = coff_section(bytes, ".bss"), *n8k = coff_section(bytes, ".tg8k");
		CHECK(bss && (get_u32(bss + 36) & 0xF00000) == 0xE00000); /* IMAGE_SCN_ALIGN_8192BYTES */
		CHECK(n8k && (get_u32(n8k + 36) & 0xF00000) == 0xE00000);
		CHECK(coff_section(bytes, ".tg16k") == NULL);
	}
	tyg_module_free(m);
}

/* link.exe aligns a common symbol like its size, up to 32: the size is raised to the alignment,
 * like LLVM's for MSVC, and only a larger alignment needs -aligncomm. */
static void coff_common_align(void) {
	tyg_module *m = new_module(TYG_ARCH_X64, TYG_OS_WINDOWS);
	CHECK(tyg_common(m, tyg_symbol(m, "c16", TYG_SYM_GLOBAL), 4, 16) == 0);
	CHECK(tyg_common(m, tyg_symbol(m, "c20", TYG_SYM_GLOBAL), 20, 16) == 0);
	CHECK(tyg_common(m, tyg_symbol(m, "c4", TYG_SYM_GLOBAL), 4, 4) == 0);
	const uint8_t *bytes = NULL;
	size_t size = 0;
	if (emit_ok(m, &bytes, &size)) {
		const uint8_t *c16 = coff_symbol(bytes, "c16"), *c20 = coff_symbol(bytes, "c20"), *c4 = coff_symbol(bytes, "c4");
		CHECK(c16 && get_u32(c16 + 8) == 16 && get_u16(c16 + 12) == 0);
		CHECK(c20 && get_u32(c20 + 8) == 20);
		CHECK(c4 && get_u32(c4 + 8) == 4);
		CHECK(!has_bytes(bytes, size, "aligncomm"));
	}
	tyg_module_free(m);

	m = new_module(TYG_ARCH_X64, TYG_OS_WINDOWS);
	CHECK(tyg_common(m, tyg_symbol(m, "c64", TYG_SYM_GLOBAL), 16, 64) == 0);
	if (emit_ok(m, &bytes, &size)) {
		const uint8_t *c64 = coff_symbol(bytes, "c64");
		CHECK(c64 && get_u32(c64 + 8) == 32);
		CHECK(has_bytes(bytes, size, "-aligncomm:c64,6"));
	}
	tyg_module_free(m);
}

int main(void) {
	long_double_arm64_linux();
	rejected_c_procs();
	c_foreign_definition();
	c_alias_calls();
	c_mid_body_prototype();
	c_alias_cycle();
	wrong_sig_owner(TYG_OUTPUT_OBJECT);
	wrong_sig_owner(TYG_OUTPUT_C);
	named_sections();
	macho_section_types();
	macho_common_align();
	macho_section_count();
	macho_reloc_order(TYG_ARCH_ARM64);
	macho_reloc_order(TYG_ARCH_X64);
	coff_align_limit();
	coff_common_align();
	printf(failures ? "unsupported: %d FAILED\n" : "unsupported: all passed\n", failures);
	return failures != 0;
}
