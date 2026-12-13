// Calls the functions test/frame.c builds with tinygen: each returns 3*n for one array, 6*n for two.
#include <stdio.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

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

static void run_frames(void) {
	expect("tg_frame_64k", tg_frame_64k(5), 15);
	expect("tg_frame_16m", tg_frame_16m(7), 21);
	expect("tg_frame_16m_2", tg_frame_16m_2(3), 18);
	expect("tg_frame_aligned", tg_frame_aligned(11), 33);
}

// the frames are bigger than the default stack (8 MiB, 1 MiB on Windows), so they run on a thread
// with a 64 MiB one
#ifdef _WIN32
static DWORD WINAPI run(LPVOID arg) {
	(void)arg;
	run_frames();
	return 0;
}

int main(void) {
	// a reservation is address space only: the pages are committed as the frame touches them
	HANDLE th = CreateThread(NULL, 64u << 20, run, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
	if (th == NULL) {
		printf("frame: no thread\n");
		return 1;
	}
	WaitForSingleObject(th, INFINITE);
	CloseHandle(th);
	if (!failed) printf("frame: ok\n");
	return failed;
}
#else
static void *run(void *arg) {
	(void)arg;
	run_frames();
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
#endif
