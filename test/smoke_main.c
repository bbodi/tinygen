// Calls the functions test/smoke.c builds with tinygen, and checks them.
// The same file builds on x86-64 Linux and Windows: the 64-bit integers are long long,
// since a Windows long has 32 bits.
#include <stdio.h>
#include <setjmp.h>

struct V { double x, y; };
struct Big { long long a, b, c; };
struct P { int x, y; };
struct C3 { char a, b, c; };
struct Q { long long a, b; };

typedef struct Point { int x, y; } Point;
enum Color { RED, GREEN = 5, BLUE };
struct Flags { unsigned a : 3; unsigned b : 5; int c; };
struct Node {
	struct Node *next; const char *name; double vals[3]; enum Color color;
	struct Flags flags; union { int i; float f; } u;
};

int tg_add(int a, int b);
int tg_abort_me(void);
long long tg_fib(long long n);
long long tg_sum(long long n);
struct V tg_vscale(struct V v, double k);
long long tg_big_sum(struct Big b);
struct Big tg_make_big(long long x);
int tg_greet(int n);
int tg_vsum(int count, ...);
double tg_vmix(int n, ...);
double tg_call_vmix(void);
double tg_mix(int a, double b, long long c, float d, int e, double f, struct P g);
struct P tg_pswap(struct P p);
int tg_c3sum(struct C3 c);
double tg_fkeep(double x);
long long tg_call_cb(long long (*cb)(long long), long long x);
long long tg_bigframe(long long n);
long long tg_bigalloca(long long n);
int tg_tls_bump(void);
long long tg_read_ext(void);
long long tg_read_ext_plain(void);
long long tg_read_ext_both(void);
int tg_weak_answer(void);
extern void *tg_weak_ptr;
long long tg_node_sum(struct Node *n, Point p);
long long tg_copy_fwd(struct Q *q, struct Q s);
long long tg_q_diff(struct Q q) { return q.a - q.b; }
long long tg_pair(const signed char *b, const short *h, const int *w);
long long tg_store_fwd(long long *a, long long *b);
extern Point tg_origin;
#ifndef _WIN32
extern int tg_prot_var;
int tg_prot_get(void);
#endif
int tg_sec_fn(int x);
#ifdef __linux__
// the linker's bounds of the section tg_code
extern char __start_tg_code[], __stop_tg_code[];
#endif
#if defined(__linux__) || defined(__APPLE__)
// MinGW's gcc would reach it through emulated TLS, which smoke's object does not have
extern _Thread_local int tg_tls_c;
#elif defined(_MSC_VER)
extern __declspec(thread) int tg_tls_c;
#endif
int tg_tls_alias_bump(void);
extern int tg_named_rw;
extern const int *tg_named_rw_ptr;
extern const int tg_named_ro, tg_alias_ro;
extern char tg_named_zero[32];
int tg_add_alias(int a, int b);
// tg_common_a and tg_common_big are only common in smoke's object; tg_common_b is defined here
extern long long tg_common_a;
extern char tg_common_big[16];
int tg_common_b = 77;
int tg_common_read(void);
// smoke's object references tg_weak_missing weakly, and nothing defines it. Not in cl's C
// output (run.bat defines TG_SMOKE_C there): cl's C has no weak symbols, so it would not link.
#if !(defined(_MSC_VER) && !defined(__clang__) && defined(TG_SMOKE_C))
extern int *tg_weak_missing_ptr;
#define TG_WEAK_MISSING 1
#endif

long long tg_ext_value = 1234;
long long tg_ext_plain = 4321;
int tg_weak_target = 99;
#if defined(__MINGW32__)
// tg_read_ext reads it as a DLL's data, through __imp_tg_ext_value: link and lld make that
// pointer for a local definition (LNK4217), GNU ld does not
long long *__imp_tg_ext_value = &tg_ext_value;
#endif

static int failures;

// The overflow checks of build_ovf, against this reference.
#define OVF_DECL(N, S, U) \
	long long tg_ovf_sadd##N(S, S, S *); long long tg_ovf_ssub##N(S, S, S *); long long tg_ovf_smul##N(S, S, S *); \
	long long tg_ovf_uadd##N(U, U, U *); long long tg_ovf_usub##N(U, U, U *); long long tg_ovf_umul##N(U, U, U *); \
	long long tg_ovfb_sadd##N(S, S, S *); long long tg_ovfb_ssub##N(S, S, S *); long long tg_ovfb_smul##N(S, S, S *); \
	long long tg_ovfb_uadd##N(U, U, U *); long long tg_ovfb_usub##N(U, U, U *); long long tg_ovfb_umul##N(U, U, U *);
OVF_DECL(8, signed char, unsigned char)
OVF_DECL(16, short, unsigned short)
OVF_DECL(32, int, unsigned)
OVF_DECL(64, long long, unsigned long long)
long long tg_ovf_fold(long long *res);
extern const long long tg_ovf_cases[];

static unsigned long long ovf_mask(int bits) { return bits == 64 ? ~0ull : (1ull << bits) - 1; }
static long long ovf_sext(unsigned long long v, int bits) {
	unsigned long long sign = 1ull << (bits - 1);
	v &= ovf_mask(bits);
	return (v & sign) ? (long long)(v | ~ovf_mask(bits)) : (long long)v;
}

// op as tyg_ovfop: sadd, uadd, ssub, usub, smul, umul. *r is the wrapped result, masked.
static int ref_ovf(int op, int bits, unsigned long long a, unsigned long long b, unsigned long long *r) {
	unsigned long long mask = ovf_mask(bits);
	int kind = op / 2;
	a &= mask;
	b &= mask;
	*r = (kind == 0 ? a + b : kind == 1 ? a - b : a * b) & mask;
	if (op % 2) {
		if (kind == 0) return a > mask - b;
		if (kind == 1) return a < b;
		if (bits <= 32) return a * b > mask;
		// the high half of the 128-bit product, from 32-bit halves
		unsigned long long al = a & 0xffffffffu, ah = a >> 32, bl = b & 0xffffffffu, bh = b >> 32;
		unsigned long long ll = al * bl, lh = al * bh, hl = ah * bl, hh = ah * bh;
		unsigned long long mid = (ll >> 32) + (lh & 0xffffffffu) + (hl & 0xffffffffu);
		return hh + (lh >> 32) + (hl >> 32) + (mid >> 32) != 0;
	}
	long long x = ovf_sext(a, bits), y = ovf_sext(b, bits);
	long long max = (long long)(mask >> 1), min = -max - 1;
	if (bits <= 32) {
		long long e = kind == 0 ? x + y : kind == 1 ? x - y : x * y;
		return e < min || e > max;
	}
	if (kind == 0) return (y > 0 && x > max - y) || (y < 0 && x < min - y);
	if (kind == 1) return (y < 0 && x > max + y) || (y > 0 && x < min + y);
	if (x > 0) return y > 0 ? x > max / y : y < min / x;
	return y > 0 ? x < min / y : x != 0 && y < max / x;
}

static int ovf_values(int bits, unsigned long long *v) {
	unsigned long long mask = ovf_mask(bits), max = mask >> 1, half = 1ull << (bits / 2);
	unsigned long long all[] = {0, 1, 2, 3, mask, mask - 1, max, max - 1, max + 1, max + 2, half, half - 1, half + 1,
	                            0x5a5a5a5a5a5a5a5aull, 1ull << (bits - 2), 0x8000000080000001ull};
	int n = (int)(sizeof(all) / sizeof(all[0]));
	for (int i = 0; i < n; i++) v[i] = all[i] & mask;
	return n;
}

static void ovf_fail(const char *what, int op, int bits, unsigned long long a, unsigned long long b, long long got, unsigned long long r) {
	printf("FAIL %s op %d bits %d: %llx, %llx gave %lld, %llx\n", what, op, bits, a, b, got, r);
	failures++;
}

#define OVF_CHECK(N, S, U) do { \
	long long (*const sf[2][3])(S, S, S *) = {{tg_ovf_sadd##N, tg_ovf_ssub##N, tg_ovf_smul##N}, {tg_ovfb_sadd##N, tg_ovfb_ssub##N, tg_ovfb_smul##N}}; \
	long long (*const uf[2][3])(U, U, U *) = {{tg_ovf_uadd##N, tg_ovf_usub##N, tg_ovf_umul##N}, {tg_ovfb_uadd##N, tg_ovfb_usub##N, tg_ovfb_umul##N}}; \
	unsigned long long vals[16]; \
	int nv = ovf_values(N, vals); \
	for (int i = 0; i < nv; i++) for (int j = 0; j < nv; j++) for (int k = 0; k < 3; k++) for (int form = 0; form < 2; form++) { \
		unsigned long long want; \
		int ovf = ref_ovf(2*k, N, vals[i], vals[j], &want); \
		S sr = 0; \
		long long got = sf[form][k]((S)vals[i], (S)vals[j], &sr); \
		if (got != ovf || (!(form && ovf) && ((unsigned long long)sr & ovf_mask(N)) != want)) \
			ovf_fail(form ? "branch" : "flag", 2*k, N, vals[i], vals[j], got, (unsigned long long)sr); \
		ovf = ref_ovf(2*k + 1, N, vals[i], vals[j], &want); \
		U ur = 0; \
		got = uf[form][k]((U)vals[i], (U)vals[j], &ur); \
		if (got != ovf || (!(form && ovf) && ((unsigned long long)ur & ovf_mask(N)) != want)) \
			ovf_fail(form ? "branch" : "flag", 2*k + 1, N, vals[i], vals[j], got, (unsigned long long)ur); \
	} \
} while (0)

static void check_ovf(void) {
	long long res[2 * 6 * 4 * 7];
	OVF_CHECK(8, signed char, unsigned char);
	OVF_CHECK(16, short, unsigned short);
	OVF_CHECK(32, int, unsigned);
	OVF_CHECK(64, long long, unsigned long long);
	long long n = tg_ovf_fold(res);
	for (long long i = 0; i < n; i++) {
		const long long *c = tg_ovf_cases + 4*i;
		int op = (int)c[0], bits = (int)c[1];
		unsigned long long want;
		int ovf = ref_ovf(op, bits, (unsigned long long)c[2], (unsigned long long)c[3], &want);
		long long wantv = op % 2 == 0 ? ovf_sext(want, bits) : (long long)want;
		if (res[2*i] != wantv || res[2*i + 1] != ovf) ovf_fail("fold", op, bits, (unsigned long long)c[2], (unsigned long long)c[3], res[2*i + 1], (unsigned long long)res[2*i]);
	}
}

#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static jmp_buf jump;

static long long twice(long long x) { return 2*x; }

// longjmp across tg_call_cb's frame: on Windows the unwinder walks it with its .pdata/.xdata
static long long escape(long long x) {
	longjmp(jump, (int)x);
	return 0;
}

int main(void) {
	CHECK(tg_abort_me() == 7);
	CHECK(tg_add(2, 40) == 42);
	CHECK(tg_add(-5, 3) == -2);
	CHECK(tg_fib(20) == 6765);
	CHECK(tg_sum(100) == 4950);
	struct V v = tg_vscale((struct V){1.5, -2.0}, 2.0);
	CHECK(v.x == 3.0 && v.y == -4.0);
	CHECK(tg_big_sum((struct Big){1, 20, 300}) == 321);
	struct Big b = tg_make_big(7);
	CHECK(b.a == 7 && b.b == 14 && b.c == 21);
	CHECK(tg_greet(42) == 14); /* prints "hello 42 1.50\n" */
	CHECK(tg_vsum(0) == 0);
	CHECK(tg_vsum(3, 1, 2, 3) == 6);
	CHECK(tg_vsum(8, 1, 2, 3, 4, 5, 6, 7, 8) == 36); /* past the registers */
	CHECK(tg_vmix(2, 0.5, (struct P){1, 2}, 0.25, (struct P){3, 4}, (struct Big){5, 6, 7}) == 28.75);
	CHECK(tg_call_vmix() == 28.75);
	CHECK(tg_mix(1, 2.5, 3, 4.5f, 5, 6.25, (struct P){7, 8}) == 37.25);
	struct P sw = tg_pswap((struct P){3, -9});
	CHECK(sw.x == -9 && sw.y == 3);
	CHECK(tg_c3sum((struct C3){1, -2, 30}) == 29);
	CHECK(tg_fkeep(1.5) == 6.0);
	CHECK(tg_call_cb(twice, 20) == 41);
	int jumped = setjmp(jump);
	if (jumped == 0) {
		tg_call_cb(escape, 77);
		CHECK(!"longjmp did not leave tg_call_cb");
	} else {
		CHECK(jumped == 77);
	}
	CHECK(tg_bigframe(5) == 15);
	CHECK(tg_bigalloca(256*1024) == 3);
	CHECK(tg_tls_bump() == 43);
	CHECK(tg_tls_bump() == 45);
	CHECK(tg_read_ext() == 1234);
	CHECK(tg_read_ext_plain() == 4321);
	CHECK(tg_read_ext_both() == 1234 + 4321 + 3);
	CHECK(tg_weak_answer() == 7);
	CHECK(tg_weak_ptr == &tg_weak_target);
	CHECK(tg_origin.x == 10 && tg_origin.y == 20);
#ifndef _WIN32
	CHECK(tg_prot_var == 41 && tg_prot_get() == 42);
#endif
	CHECK(tg_sec_fn(5) == 11 && tg_sec_fn(-3) == -1);
#ifdef __linux__
	CHECK((char *)tg_sec_fn >= __start_tg_code && (char *)tg_sec_fn < __stop_tg_code);
#endif
	CHECK(tg_tls_alias_bump() == 6 && tg_tls_alias_bump() == 7);
#if defined(__linux__) || defined(__APPLE__) || defined(_MSC_VER)
	CHECK(tg_tls_c == 7);
#endif
	CHECK(tg_named_rw == 21 && tg_named_rw_ptr == &tg_named_ro && *tg_named_rw_ptr == 22);
	{
		// compilers take two declared objects to differ, and fold &a == &b to false
		const int *volatile ro = &tg_named_ro;
		CHECK(ro == &tg_alias_ro && tg_alias_ro == 22);
	}
	CHECK(((unsigned long long)(size_t)tg_named_zero & 15) == 0 && tg_named_zero[0] == 0 && tg_named_zero[31] == 0);
	tg_named_zero[31] = 1;
	CHECK(tg_add_alias(2, 3) == 5);
	CHECK(tg_common_a == 0 && tg_common_read() == 77);
	tg_common_a = 5;
	CHECK(tg_common_read() == 82);
#ifndef _MSC_VER
	// link.exe skips -aligncomm: a common gets the alignment of its size, up to 32
	CHECK(((unsigned long long)(size_t)tg_common_big & 63) == 0);
#endif
	CHECK(tg_common_big[15] == 0);
#ifdef TG_WEAK_MISSING
	CHECK(tg_weak_missing_ptr == NULL);
#endif
	struct Node n = {0};
	n.color = GREEN;
	n.flags.c = 100;
	CHECK(tg_node_sum(&n, (Point){1, 2}) == 108);
	struct Q q = {1, 2};
	CHECK(tg_copy_fwd(&q, (struct Q){3, 4}) == 504109);
	CHECK(q.a == 100 && q.b == 9);
	{
		signed char pb[3] = {-3, -100, 5};
		short ph[3] = {-30000, 1234, 7};
		int pw[3] = {-2000000000, 1999999999, 9};
		CHECK(tg_pair(pb + 0, ph, pw) == (-100 - 2*-3 + 7*-30000 - 1234 + 3*1999999999LL - -2000000000LL));
		CHECK(tg_pair(pb + 1, ph + 1, pw + 1) == (5 - 2*-100 + 7*1234 - 7 + 3*9 - 1999999999LL));
	}
	{
		long long sa[3] = {0, 0, 0}, sb = 0;
		CHECK(tg_store_fwd(sa, &sb) == 6 + 0x2222222211111111LL + 6000);
		CHECK(tg_store_fwd(sa, sa + 1) == 7 + 0x2222222211111111LL + 6000);
		CHECK(tg_store_fwd(sa, sa) == 6 + 7 + 6000);
	}
	check_ovf();
	printf(failures ? "%d FAILED\n" : "all passed\n", failures);
	return failures != 0;
}
