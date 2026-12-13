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

int main(void) {
	int failures = 0;
	if (!aborts(INT64_MAX / 8 + 1)) { printf("FAIL: cap * 8 overflows, no panic\n"); failures++; }
	if (!aborts(INT64_MAX)) { printf("FAIL: INT64_MAX items, no panic\n"); failures++; }
	if (aborts(1000)) { printf("FAIL: a small array panicked\n"); failures++; }
	if (failures) return 1;
	printf("grow: ok\n");
	return 0;
}
