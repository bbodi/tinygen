// Runs the code of coverage.c, from its object or from its C output. With -DCOV_FREESTANDING it
// has no libc, for run.sh's arm64 Linux build under qemu-aarch64 where the host has no arm64 libc:
// it brings its own _start, write and exit, memmove and memset.
#include <stdint.h>
#include <stddef.h>

extern void tg_move_dyn(void *dst, void *src, long long n);
extern void tg_noalias_add(long long *a, long long *b);
extern void *tg_proto_addr(void);
extern long long tg_blocks(long long n);
extern long long tg_volatile(void);
extern long long tg_vis_default(void), tg_vis_hidden(void), tg_vis_protected(void), tg_vis_hidden_protected(void), tg_vis_read(void);

#ifdef COV_FREESTANDING
void *memmove(void *d, const void *s, size_t n) {
	unsigned char *dp = d;
	const unsigned char *sp = s;
	if (dp < sp) { while (n--) *dp++ = *sp++; }
	else { dp += n; sp += n; while (n--) *--dp = *--sp; }
	return d;
}
void *memcpy(void *d, const void *s, size_t n) { return memmove(d, s, n); }
void *memset(void *d, int c, size_t n) {
	unsigned char *dp = d;
	while (n--) *dp++ = (unsigned char)c;
	return d;
}
static void out(const char *s) {
	size_t n = 0;
	while (s[n]) n++;
	register long x0 __asm__("x0") = 1;
	register const char *x1 __asm__("x1") = s;
	register long x2 __asm__("x2") = (long)n;
	register long x8 __asm__("x8") = 64; // write
	__asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
}
static void quit(int code) {
	register long x0 __asm__("x0") = code;
	register long x8 __asm__("x8") = 94; // exit_group
	__asm__ volatile("svc 0" : : "r"(x0), "r"(x8));
	for (;;) {}
}
#else
#include <stdio.h>
#include <stdlib.h>
static void out(const char *s) { fputs(s, stdout); }
static void quit(int code) { exit(code); }
#endif

static int failed;
#define STR2(x) #x
#define STR(x) STR2(x)
#define EXPECT(cond) do { if (!(cond)) { out("coverage_main.c:" STR(__LINE__) ": " #cond "\n"); failed = 1; } } while (0)

static int run(void) {
	char buf[16] = "0123456789";
	// overlapping, forward then backward: a move, not a copy
	tg_move_dyn(buf + 2, buf, 8);
	EXPECT(buf[0] == '0' && buf[1] == '1' && buf[2] == '0' && buf[3] == '1' && buf[9] == '7');
	for (int i = 0; i < 10; i++) buf[i] = (char)('0' + i);
	tg_move_dyn(buf, buf + 2, 8);
	EXPECT(buf[0] == '2' && buf[7] == '9' && buf[8] == '8' && buf[9] == '9');
	tg_move_dyn(buf, buf, 0); // n of 0 touches nothing
	EXPECT(buf[0] == '2');

	long long a = 3, b = 4;
	tg_noalias_add(&a, &b);
	EXPECT(a == 7 && b == 4);

	long long (*callee)(long long) = (long long (*)(long long))tg_proto_addr();
	EXPECT(callee != NULL && callee(5) == 6);
	EXPECT(tg_blocks(10) == 12);
	EXPECT(tg_volatile() == 7);
	EXPECT(tg_vis_default() == 1 && tg_vis_hidden() == 2 && tg_vis_protected() == 3 && tg_vis_hidden_protected() == 4);
	EXPECT(tg_vis_read() == 1);
	return failed;
}

#ifdef COV_FREESTANDING
void _start(void) {
	int r = run();
	out(r ? "coverage: FAILED\n" : "coverage: all passed\n");
	quit(r);
}
#else
int main(void) {
	int r = run();
	out(r ? "coverage: FAILED\n" : "coverage: all passed\n");
	return r;
}
#endif
