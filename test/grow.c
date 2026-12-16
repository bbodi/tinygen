/* An array that cannot grow must hit a TG_PANIC, not overflow or loop. POSIX only: the
 * panic aborts, so each case runs in a child process. Needs src/tinygen.c's internals. */
#include "../src/tinygen.c"
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

TG_ARRAY(Words, i64);

static int aborts(isize need) {
	pid_t pid = fork();
	if (pid == 0) {
		Words w;
		memset(&w, 0, sizeof(w));
		/* the panic message is expected */
		int fd = open("/dev/null", O_WRONLY);
		if (fd >= 0) {
			dup2(fd, 2);
			close(fd);
		}
		tg_array_reserve(&w, need);
		_exit(0);
	}
	int st = 0;
	waitpid(pid, &st, 0);
	return WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT;
}

/* Interleaved queries on two locals, including writes at both ends of (pos, hi]. */
static int write_intervals(void) {
	enum { N = 512 };
	i32 writes[2*N], next[2] = {0, N};
	if (tg__alloc_written(NULL, &next[0], 0, 0, 10)) return 0;
	for (i32 i = 0; i < N; i++) {
		writes[i] = 4*i;
		writes[N+i] = 4*i + 2;
	}
	for (i32 pos = 0; pos <= 4*N; pos++) {
		for (i32 l = 0; l < 2; l++) {
			i32 end = (l+1)*N;
			i32 k = l*N;
			while (k < end && writes[k] <= pos) k++;
			for (i32 hi = pos+4; hi >= pos; hi--) {
				bool hit = tg__alloc_written(writes, &next[l], end, pos, hi);
				if (hit != (k < end && writes[k] <= hi) || next[l] != k) return 0;
			}
		}
	}
	return 1;
}

int main(void) {
	int failures = 0;
	if (!write_intervals()) { printf("FAIL: local write interval\n"); failures++; }
	if (!aborts(INT64_MAX / 8 + 1)) { printf("FAIL: cap * 8 overflows, no panic\n"); failures++; }
	if (!aborts(INT64_MAX)) { printf("FAIL: INT64_MAX items, no panic\n"); failures++; }
	if (aborts(1000)) { printf("FAIL: a small array panicked\n"); failures++; }
	if (failures) return 1;
	printf("grow: ok\n");
	return 0;
}
