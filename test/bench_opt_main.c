// Runs the kernels of test/bench_opt.c, linked in as a native object or as compiled C. For each
// it prints one line, "kernel <name> <checksum> <ms>", with the best time of its samples, then
// "total <ms>". test/bench_opt_run.sh compares the checksums and the times.
#define _POSIX_C_SOURCE 200112L // clock_gettime under -std=c99 on glibc
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif

int64_t bench_sum_slice(const int64_t *data, int64_t len);
double  bench_dot_f64(const double *a, const double *b, int64_t n);
int64_t bench_matmul(const double *a, const double *b, double *c, int64_t n);
int64_t bench_heapsort(int64_t *arr, int64_t n);
int64_t bench_switch_vm(const uint8_t *code, int64_t len, int64_t seed);
int64_t bench_hash_divrem(int64_t n, int64_t seed);
int64_t bench_struct_chain(int64_t n, int64_t seed);
int64_t bench_leaf_calls(const int64_t *arr, int64_t n);
int64_t bench_cse_dom(const int64_t *arr, int64_t n);
int64_t bench_tree_walk(const int64_t *nodes, int64_t root, int64_t steps);

static double now_ms(void) {
#ifdef _WIN32
	LARGE_INTEGER c, f;
	QueryPerformanceCounter(&c);
	QueryPerformanceFrequency(&f);
	return (double)c.QuadPart*1e3/(double)f.QuadPart;
#else
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec*1e3 + t.tv_nsec/1e6;
#endif
}

enum { N = 2048, MAT = 48, NODES = 1023, CODE = 4096 };
static int64_t ints[N], scratch[N], nodes[NODES*4];
static double fa[N], fb[N], ma[MAT*MAT], mb[MAT*MAT], mc[MAT*MAT];
static uint8_t code[CODE];

static uint64_t rng_state = 0x2545f4914f6cdd1d;
static uint64_t rng(void) {
	rng_state ^= rng_state << 13;
	rng_state ^= rng_state >> 7;
	rng_state ^= rng_state << 17;
	return rng_state;
}

static void setup(void) {
	for (int i = 0; i < N; i++) {
		ints[i] = (int64_t)(rng() % 4001) - 2000;
		// not exact in binary, so a different order of the additions shows in the sum
		fa[i] = (double)(rng() % 1000) / 7.0;
		fb[i] = (double)(rng() % 1000) / 11.0 - 40.0;
	}
	for (int i = 0; i < MAT*MAT; i++) {
		ma[i] = (double)(rng() % 1000) / 7.0;
		mb[i] = (double)(rng() % 1000) / 11.0 - 40.0;
	}
	// a loop of 64 instructions, which the branch predictor learns: random code would time only
	// its misses, the same for any lowering of the switch; 16 and 17 take the default
	for (int i = 0; i < CODE; i++) code[i] = i < 64 ? (uint8_t)(rng() % 18) : code[i - 64];
	// a complete binary tree whose nodes are shuffled in memory, the root at place[0]
	static int64_t place[NODES];
	for (int i = 0; i < NODES; i++) place[i] = i;
	for (int i = NODES - 1; i > 0; i--) {
		int j = (int)(rng() % (uint64_t)(i + 1));
		int64_t t = place[i];
		place[i] = place[j];
		place[j] = t;
	}
	for (int i = 0; i < NODES; i++) {
		int64_t *n = &nodes[place[i]*4];
		n[0] = 2*i + 1 < NODES ? place[2*i + 1] : -1;
		n[1] = 2*i + 2 < NODES ? place[2*i + 2] : -1;
		n[2] = (int64_t)(rng() % 1000);
		if (i == 0) nodes[3] = place[0]; // the unused fourth field of node 0 holds the root
	}
}

static int64_t run_sum_slice(int r)    { return bench_sum_slice(ints, N - (r & 7)); }
static int64_t run_dot_f64(int r)      { double d = bench_dot_f64(fa, fb, N - (r & 7)); int64_t v; memcpy(&v, &d, 8); return v; }
static int64_t run_matmul(int r)       { ma[0] = r; return bench_matmul(ma, mb, mc, MAT); }
static int64_t run_heapsort(int r)     { memcpy(scratch, ints, sizeof(scratch)); scratch[r % N] = r; return bench_heapsort(scratch, N); }
static int64_t run_switch_vm(int r)    { return bench_switch_vm(code, CODE, r); }
static int64_t run_hash_divrem(int r)  { return bench_hash_divrem(1000, r); }
static int64_t run_struct_chain(int r) { return bench_struct_chain(1000, r); }
static int64_t run_leaf_calls(int r)   { return bench_leaf_calls(ints, N - (r & 7)); }
static int64_t run_cse_dom(int r)      { return bench_cse_dom(ints, N - (r & 7)); }
static int64_t run_tree_walk(int r)    { return bench_tree_walk(nodes, nodes[3], 100 + (r & 7)); }

// reps: a sample takes about 25 ms with gcc -O2 on a recent x86-64
static const struct { const char *name; int64_t (*run)(int r); int reps; } kernels[] = {
	{"sum_slice",    run_sum_slice,    40000},
	{"dot_f64",      run_dot_f64,      13000},
	{"matmul",       run_matmul,       350},
	{"heapsort",     run_heapsort,     280},
	{"switch_vm",    run_switch_vm,    4000},
	{"hash_divrem",  run_hash_divrem,  6500},
	{"struct_chain", run_struct_chain, 20000},
	{"leaf_calls",   run_leaf_calls,   7500},
	{"cse_dom",      run_cse_dom,      12000},
	{"tree_walk",    run_tree_walk,    7000},
};

// Samples per kernel: at most this many, and none after the budget, so a slow backend ends too.
enum { SAMPLES = 5 };
static const double budget_ms = 120;

static uint64_t sample(int64_t (*run)(int r), int reps) {
	uint64_t h = 0xcbf29ce484222325;
	for (int r = 0; r < reps; r++) h = (h ^ (uint64_t)run(r)) * 0x100000001b3;
	return h;
}

int main(void) {
	int failed = 0;
	double start = now_ms();
	setup();
	for (size_t i = 0; i < sizeof(kernels)/sizeof(kernels[0]); i++) {
		double best = 0, spent = 0;
		uint64_t sum = 0;
		sample(kernels[i].run, kernels[i].reps/8 + 1); // warm up
		for (int s = 0; s < SAMPLES && (s == 0 || spent < budget_ms); s++) {
			double t0 = now_ms();
			uint64_t h = sample(kernels[i].run, kernels[i].reps);
			double t = now_ms() - t0;
			if (s == 0 || t < best) best = t;
			spent += t;
			if (s == 0) sum = h;
			if (h != sum) {
				fprintf(stderr, "bench_opt_main: %s is not deterministic\n", kernels[i].name);
				failed = 1;
			}
		}
		printf("kernel %s %016llx %.3f\n", kernels[i].name, (unsigned long long)sum, best);
	}
	printf("total %.1f\n", now_ms() - start);
	return failed;
}
