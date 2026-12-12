// Calls the functions test/frame.c builds with tinygen: each returns 3*n for one array, 6*n for two.
#include <pthread.h>
#include <stdio.h>

long long tg_frame_64k(long long n);
long long tg_frame_16m(long long n);
long long tg_frame_16m_2(long long n);
long long tg_frame_aligned(long long n);

static int failed;

static void expect(char const *name, long long got, long long want) {
	if (got != want) {
		printf("%s: got %lld, want %lld\n", name, got, want);
		failed = 1;
	}
}

// the frames are bigger than the 8 MiB default stack, so they run on a thread with a larger one
static void *run(void *arg) {
	(void)arg;
	expect("tg_frame_64k", tg_frame_64k(5), 15);
	expect("tg_frame_16m", tg_frame_16m(7), 21);
	expect("tg_frame_16m_2", tg_frame_16m_2(3), 18);
	expect("tg_frame_aligned", tg_frame_aligned(11), 33);
	return NULL;
}

int main(void) {
	pthread_attr_t attr;
	pthread_t th;
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 64u << 20);
	if (pthread_create(&th, &attr, run, NULL) != 0) {
		printf("frame: no thread\n");
		return 1;
	}
	pthread_join(th, NULL);
	if (!failed) printf("frame: ok\n");
	return failed;
}
