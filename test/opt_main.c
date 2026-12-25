// Runs the code of opt.c, whose comments have the C of each procedure, and checks it against the
// same computation here.
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct Flag { signed char count; long long value; int flags; };
struct DPair { double a, b; };
struct Quad { long long a, b, c, d; };

void tg_opt_ovf(long long a, long long b, struct Flag *q);
void tg_opt_cas(long long a, long long b, struct Flag *q);
long long tg_opt_irr(long long n);
long long tg_opt_immutable_32(long long n);
long long tg_opt_immutable_64(long long n);
long long tg_opt_as_variadic_pair(long long a);
long long tg_opt_as_variadic(long long a);
long long tg_opt_calls_vsum(long long a);
long long tg_opt_switch(long long x);
long long tg_opt_split(long long a, int b, double c);
double tg_opt_float_arg(double a, double b);
long long tg_opt_reuse(long long *a, long long *b, long long x);
int tg_opt_implied_s(long long a, long long b);
int tg_opt_implied_u(long long a, long long b);
void tg_opt_div_s8(int8_t n, long long *out);
void tg_opt_div_u8(uint8_t n, long long *out);
void tg_opt_div_s16(int16_t n, long long *out);
void tg_opt_div_u16(uint16_t n, long long *out);
void tg_opt_div_s32(int32_t n, long long *out);
void tg_opt_div_u32(uint32_t n, long long *out);
void tg_opt_div_s64(int64_t n, long long *out);
void tg_opt_div_u64(uint64_t n, long long *out);
long long tg_opt_invariant(long long a, long long b, long long n);
long long tg_opt_invariant_div(long long a, long long b, long long n);
long long tg_opt_search_64(long long x);
long long tg_opt_search_32(int x);
long long tg_opt_late(long long x);
void tg_opt_turn(struct Quad *q, long long k);
long long tg_opt_byval(struct Quad *q, long long k);
long long tg_opt_swap(long long a, long long b);
long long tg_opt_fib(long long n);
int tg_opt_weak(void);
long long tg_opt_count_slt32(int start, int n);
long long tg_opt_count_ult32(unsigned start, unsigned n);
long long tg_opt_count_ne32(int start, int n);
long long tg_opt_count_slt64(long long start, long long n);
long long tg_opt_count_ult64(unsigned long long start, unsigned long long n);
long long tg_opt_count_ne64(long long start, long long n);
long long tg_opt_count_large(int start, int n);

extern long long tg_opt_divisors[]; // 0 ends them
extern long long tg_opt_cases[];
extern long long tg_opt_case_count;

// what opt.c calls
int opt_weak(void) { return 2; }
double opt_dpair(struct DPair v) { return v.a - 4*v.b; }
// the sum of n arguments: a long long, a double (doubled) and a long long, in turn
long long opt_vsum(int n, ...) {
	va_list ap;
	long long s = 0;
	va_start(ap, n);
	for (int i = 0; i < n; i++) s += i%3 == 1 ? (long long)(2*va_arg(ap, double)) : va_arg(ap, long long);
	va_end(ap);
	return s;
}

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL opt_main.c:%d: %s\n", __LINE__, #c); failures++; } } while (0)
#define EQ(got, want) do { \
	long long g_ = (long long)(got), w_ = (long long)(want); \
	if (g_ != w_) { printf("FAIL opt_main.c:%d: %s is %lld, not %lld\n", __LINE__, #got, g_, w_); failures++; } \
} while (0)
#define COUNT(a) ((int)(sizeof(a)/sizeof((a)[0])))

static const long long edges[] = {
	0, 1, -1, 2, -2, 3, 7, -7, 100, 12345, -12345, INT32_MAX, INT32_MIN, (long long)INT32_MAX + 1,
	UINT32_MAX, INT64_MAX, INT64_MAX - 1, INT64_MIN, INT64_MIN + 1,
};

static void run_regressions(void) {
	static const long long pairs[][2] = {{5, 3}, {INT64_MAX, 1}, {INT64_MIN, -1}, {INT64_MAX, INT64_MIN}, {-1, -1}, {INT64_MAX, INT64_MAX}};
	for (int i = 0; i < COUNT(pairs); i++) {
		long long a = pairs[i][0], b = pairs[i][1];
		long long sum = (long long)((unsigned long long)a + (unsigned long long)b);
		int over = (a >= 0) == (b >= 0) && (sum >= 0) != (a >= 0);
		struct Flag q = {3, 0, 40};
		tg_opt_ovf(a, b, &q);
		EQ(q.value, sum);
		EQ(q.flags, 40 + 3*over);
		EQ(q.count, 0);
		// the first round exchanges, and the next ones only when a is b
		struct Flag s = {3, a, 40};
		tg_opt_cas(a, b, &s);
		EQ(s.value, b);
		EQ(s.flags, a == b ? 43 : 41);
		struct Flag t = {2, a ^ 1, 40};
		tg_opt_cas(a, b, &t);
		EQ(t.value, a ^ 1);
		EQ(t.flags, 40);
	}

	EQ(tg_opt_irr(2), 3002);
	for (int n = -1; n < 40; n++) {
		long long i = 0, r = 0, s = 0;
		while (i < n) {
			int enter = r & 1;
			do {
				if (enter) s++;
				i++;
				r++;
				enter = 1;
			} while (r%3 != 0);
		}
		EQ(tg_opt_irr(n), i*1000 + s);
	}

	EQ(tg_opt_immutable_32(3), 6);
	EQ(tg_opt_immutable_64(3), 6);
	for (long long n = 0; n < 14; n++) {
		EQ(tg_opt_immutable_32(n), n*(n + 1)/2);
		EQ(tg_opt_immutable_64(n), n*(n + 1)/2);
	}

	// Apple arm64 passes variadic arguments on the stack, where these callees do not look
#if !(defined(__APPLE__) && defined(__aarch64__))
	EQ(tg_opt_as_variadic_pair(3), 357);
	EQ(tg_opt_as_variadic(3), 357);
#endif
	EQ(tg_opt_calls_vsum(4), (4 + 5 + 5) + (14 + 5 + 15));

	for (long long x = -5; x < 70; x++) {
		long long i = x - 3;
		EQ(tg_opt_switch(x), i >= 0 && i%7 == 0 && i/7 < 8 ? x*(100 + i/7) : -1);
	}
	EQ(tg_opt_switch(INT64_MIN), -1);
	EQ(tg_opt_switch(INT64_MAX), -1);
	EQ(tg_opt_switch(3 + ((long long)1 << 32)), -1);
}

static void run_values(void) {
	long long bits;
	double c = -7.75;
	memcpy(&bits, &c, 8);
	EQ(tg_opt_split(12, -3, c), ((12 + -2*1000 + -7) ^ bits) + -3);
	CHECK(tg_opt_float_arg(1.5, 0.25) == (1.5 - 4*0.25) + (0.25 - 4*1.5));

	for (long long x = -3; x <= 3; x++) for (int same = 0; same < 2; same++) {
		long long a = 11, b = 13, u = 11, v = 13;
		long long *q = same ? &a : &b, *r = same ? &u : &v;
		long long s = u*x + u*x;
		*r = s;
		s += u*x;
		if (x > 0) s += u*x;
		else u = 5;
		s += u*x;
		EQ(tg_opt_reuse(&a, q, x), s);
		EQ(a, u);
		EQ(b, v);
	}

	for (int i = 0; i < COUNT(edges); i++) for (int j = 0; j < COUNT(edges); j++) {
		long long a = edges[i], b = edges[j];
		unsigned long long ua = (unsigned long long)a, ub = (unsigned long long)b;
		int want = 0;
		for (int k = 0; k < 2; k++) {
			int is[10] = {a == b, a != b, a < b, a <= b, a > b, a >= b, ua < ub, ua <= ub, ua > ub, ua >= ub};
			for (int n = 0; n < 10; n++) want |= is[n] << (10*k + n);
			long long t = a; a = b; b = t;
			unsigned long long ut = ua; ua = ub; ub = ut;
		}
		EQ(tg_opt_implied_s(a, b), want);
		EQ(tg_opt_implied_u(a, b), want);
	}
}

// Checks name(n) for every divisor. `skip` is the divisor opt.c leaves out besides 0.
#define DIVIDE(name, T, n, is_signed) do { \
	static long long out[128]; \
	T n_ = (T)(n); \
	name(n_, out); \
	for (int i_ = 0; tg_opt_divisors[i_] != 0; i_++) { \
		T d_ = (T)tg_opt_divisors[i_]; \
		if (d_ == 0 || (is_signed && d_ == (T)-1)) continue; \
		if (out[2*i_] != (long long)(T)(n_ / d_) || out[2*i_ + 1] != (long long)(T)(n_ % d_)) { \
			printf("FAIL %s: %lld by %lld gives %lld and %lld\n", #name, (long long)n_, (long long)d_, out[2*i_], out[2*i_ + 1]); \
			failures++; \
		} \
	} \
} while (0)

static void divide(long long n) {
	DIVIDE(tg_opt_div_s8, int8_t, n, 1);
	DIVIDE(tg_opt_div_u8, uint8_t, n, 0);
	DIVIDE(tg_opt_div_s16, int16_t, n, 1);
	DIVIDE(tg_opt_div_u16, uint16_t, n, 0);
	DIVIDE(tg_opt_div_s32, int32_t, n, 1);
	DIVIDE(tg_opt_div_u32, uint32_t, n, 0);
	DIVIDE(tg_opt_div_s64, int64_t, n, 1);
	DIVIDE(tg_opt_div_u64, uint64_t, n, 0);
}

static void run_divisions(void) {
	int count = 0;
	while (tg_opt_divisors[count] != 0) count++;
	CHECK(count > 0 && count <= 64); // out's room
	if (count > 64) return;
	for (long long n = -40000; n <= 70000; n += n >= -300 && n < 300 ? 1 : 7) divide(n);
	for (int i = 0; i < COUNT(edges); i++) divide(edges[i]);
	// beside the multiples of each divisor, where a quotient steps
	for (int i = 0; i < count; i++) {
		unsigned long long d = (unsigned long long)tg_opt_divisors[i];
		static const unsigned long long times[] = {1, 2, 3, 1000, 0x7fffffff, 0x80000000u, 0xffffffffu};
		for (int k = 0; k < COUNT(times); k++) for (int by = -1; by <= 1; by++) {
			divide((long long)(d*times[k] + (unsigned long long)(long long)by));
			divide((long long)(~(unsigned long long)0/d*d + (unsigned long long)(long long)by));
			divide((long long)(0xffffffffu/(d < 0xffffffffu ? d : 1)*d + (unsigned long long)(long long)by));
		}
	}
	unsigned long long x = 0x9e3779b97f4a7c15ull;
	for (int i = 0; i < 2000; i++) {
		x ^= x << 13; x ^= x >> 7; x ^= x << 17;
		divide((long long)(x >> (i%64)));
	}
}

static void run_loops_and_switches(void) {
	for (long long n = -1; n < 9; n++) {
		long long a = 6, b = -7, s = 0, l = b;
		for (long long i = 0; i < n; i++) {
			s += (a*b ^ 3) + a;
			s ^= l;
			l += i;
		}
		EQ(tg_opt_invariant(a, b, n), s + l);
	}
	EQ(tg_opt_invariant_div(100, 7, 5), 70);
	EQ(tg_opt_invariant_div(100, 0, 0), 0); // a division in front of the loop would trap
	EQ(tg_opt_invariant_div(INT64_MIN, -1, 0), 0);

	CHECK(tg_opt_case_count > 0);
	for (int i = 0; i < tg_opt_case_count; i++) for (int by = -1; by <= 1; by++) {
		long long x = (long long)((unsigned long long)tg_opt_cases[i] + (unsigned long long)(long long)by);
		long long want64 = -1, want32 = -1;
		for (int k = (int)tg_opt_case_count - 1; k >= 0; k--) {
			if (tg_opt_cases[k] == x) want64 = k;
			if ((int)tg_opt_cases[k] == (int)x) want32 = k;
		}
		EQ(tg_opt_search_64(x), want64);
		EQ(tg_opt_search_32((int)x), want32);
	}
}

static long long late(long long x) { return x < 0 ? -x : x + 7; }
static long long fib(long long n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }

static void run_inlined(void) {
	for (long long x = -4; x < 4; x++) EQ(tg_opt_late(x), late(x)*late(x + 1));
	struct Quad q = {1, 2, 3, 4};
	EQ(tg_opt_byval(&q, 50), 511); // the callee changed its copy, not q
	CHECK(q.a == 1 && q.b == 2 && q.c == 3 && q.d == 4);
	tg_opt_turn(&q, 50); // the result goes over the argument
	CHECK(q.a == 2 && q.b == 3 && q.c == 4 && q.d == 51);
	EQ(tg_opt_swap(10, 4), 4 - 30);
	for (long long n = -1; n < 20; n++) EQ(tg_opt_fib(n), fib(n) + 1);
	EQ(tg_opt_weak(), 20);
}

// The C of build_count, on unsigned numbers so that it wraps. T is the counter's type for the test.
#define COUNT_LOOP(name, T, U, S, cc, start, n, large) do { \
	U i_ = (U)(start), n_ = (U)(n); \
	unsigned long long h_ = 0; \
	for (; (T)i_ cc (T)n_; i_++) { \
		unsigned long long x_ = (unsigned long long)(long long)(S)i_; \
		h_ = h_*31 + x_; \
		if (large) { if (h_ & 1) h_ += 5; else h_ ^= x_; } \
	} \
	EQ(name((T)(start), (T)(n)), h_); \
} while (0)

static void run_counts(void) {
	// from each start, 0 to 17 rounds: less than, equal to and past a multiple of the unrolled ones
	static const uint32_t s32[] = {0, 1, 0u - 9, INT32_MAX - 17, INT32_MAX - 5, 0x80000000u, 0x80000000u - 2, 0xffffffffu - 17, 0xffffffffu - 3};
	for (int i = 0; i < COUNT(s32); i++) for (uint32_t k = 0; k < 18; k++) {
		uint32_t a = s32[i], b = a + k;
		COUNT_LOOP(tg_opt_count_ne32, int, uint32_t, int32_t, !=, a, b, 0);
		// a bound that wrapped is below the start, and the loop runs no round
		COUNT_LOOP(tg_opt_count_slt32, int, uint32_t, int32_t, <, a, b, 0);
		COUNT_LOOP(tg_opt_count_ult32, unsigned, uint32_t, int32_t, <, a, b, 0);
		COUNT_LOOP(tg_opt_count_large, int, uint32_t, int32_t, <, a, b, 1);
		uint64_t c = (uint64_t)(int64_t)(int32_t)a, d = c + k;
		COUNT_LOOP(tg_opt_count_slt64, long long, uint64_t, int64_t, <, c, d, 0);
		COUNT_LOOP(tg_opt_count_ult64, unsigned long long, uint64_t, int64_t, <, c, d, 0);
		COUNT_LOOP(tg_opt_count_ne64, long long, uint64_t, int64_t, !=, c, d, 0);
		uint64_t e = (uint64_t)INT64_MAX - 9;
		COUNT_LOOP(tg_opt_count_slt64, long long, uint64_t, int64_t, <, e, e + k, 0);
		COUNT_LOOP(tg_opt_count_ult64, unsigned long long, uint64_t, int64_t, <, e, e + k, 0);
		COUNT_LOOP(tg_opt_count_ne64, long long, uint64_t, int64_t, !=, e, e + k, 0);
	}
	// bounds near the least value, where n - (rounds - 1) wraps
	for (int k = 0; k < 6; k++) {
		COUNT_LOOP(tg_opt_count_slt32, int, uint32_t, int32_t, <, INT32_MIN, INT32_MIN + k, 0);
		COUNT_LOOP(tg_opt_count_slt32, int, uint32_t, int32_t, <, INT32_MAX, INT32_MIN + k, 0);
		COUNT_LOOP(tg_opt_count_slt32, int, uint32_t, int32_t, <, 0, INT32_MIN + k, 0);
		COUNT_LOOP(tg_opt_count_large, int, uint32_t, int32_t, <, 5, INT32_MIN + k, 1);
		COUNT_LOOP(tg_opt_count_ult32, unsigned, uint32_t, int32_t, <, 0xffffffffu, k, 0);
		COUNT_LOOP(tg_opt_count_ult32, unsigned, uint32_t, int32_t, <, 0, k, 0);
		COUNT_LOOP(tg_opt_count_slt64, long long, uint64_t, int64_t, <, INT64_MIN, INT64_MIN + k, 0);
		COUNT_LOOP(tg_opt_count_slt64, long long, uint64_t, int64_t, <, INT64_MAX, INT64_MIN + k, 0);
		COUNT_LOOP(tg_opt_count_ult64, unsigned long long, uint64_t, int64_t, <, ~(uint64_t)0, k, 0);
	}
	COUNT_LOOP(tg_opt_count_slt32, int, uint32_t, int32_t, <, -500, 500, 0);
	COUNT_LOOP(tg_opt_count_large, int, uint32_t, int32_t, <, -500, 501, 1);
}

int main(void) {
	run_regressions();
	run_values();
	run_divisions();
	run_loops_and_switches();
	run_inlined();
	run_counts();
	if (failures) { printf("opt: %d failures\n", failures); return 1; }
	printf("opt: all passed\n");
	return 0;
}
