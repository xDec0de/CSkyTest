#include "cst.h"
#include <execinfo.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/syscall.h>

/*
 - From cst.c
 */

bool	cst_is_on_test(void);
bool	cst_is_on_fork(void);
void	cst_set_failed(void);

/*
 - From cst_backtrace.c
 */

int		cst_bt_capture(cst_frame *frames, int skip, bool crashed);
void	cst_bt_print(const cst_frame *frames, int size);

/*
 - Crash reports. A crash can happen anywhere, even inside malloc, so the
 - handler only takes note of it and the runner prints it
 */

#define CST_MAX_CRASHES 1024 // Until the runner prints them, as there can be many processes and threads

typedef struct cst_crash {
	bool ready; // Its process could die while writing it
	int signum;
	char name[256];
	bool on_fork;
	bool on_thread;
	bool has_backtrace;
	int size;
	cst_frame frames[CST_MAX_BT];
} cst_crash;

typedef struct cst_crashes {
	int used;
	cst_crash list[CST_MAX_CRASHES];
} cst_crashes;

static cst_crashes *g_crashes = NULL; // Shared with the tests' processes
static pid_t g_runner = 0;

static cst_crash *new_crash(void) {
	int i = __atomic_fetch_add(&g_crashes->used, 1, __ATOMIC_RELAXED);

	return i < CST_MAX_CRASHES ? &g_crashes->list[i] : NULL;
}

static bool is_same(const cst_crash *a, const cst_crash *b) {
	if (a->signum != b->signum || a->on_fork != b->on_fork || a->on_thread != b->on_thread || a->size != b->size)
		return false;
	for (int i = 0; i < a->size; i++)
		if (a->frames[i].addr != b->frames[i].addr)
			return false;
	return true;
}

// Takes this crash and the ones that are like it, and tells how many there were
static int take_same(cst_crash *crash, const cst_crash *end) {
	int count = 0;

	for (cst_crash *other = crash; other < end; other++) {
		if (other->ready && is_same(crash, other)) {
			other->ready = false;
			count++;
		}
	}
	return count;
}

static void print_place(const cst_crash *crash, int count) {
	if (count > 1)
		fprintf(stderr, CST_RED"  %i %s were at"CST_GRAY":"CST_RES"\n", count, crash->on_thread ? "threads" : "child processes");
	else
		fprintf(stderr, CST_RED"  %s was at"CST_GRAY":"CST_RES"\n",
			crash->on_thread ? "Thread" : crash->on_fork ? "Child process" : "Test");
}

static void print_crash(const cst_crash *crash, int count) {
	fprintf(stderr, CST_BRED"💥 %s "CST_GRAY"-"CST_RED" Crashed with signal %i (%s)",
		crash->name, crash->signum, strsignal(crash->signum));
	if (crash->on_fork && count > 1)
		fprintf(stderr, " on %i child processes", count);
	else if (crash->on_fork)
		fprintf(stderr, " on a child process");
	fprintf(stderr, "\n"CST_RES);
}

static void print_crashes(const cst_crash *end, bool timed_out, bool on_thread) {
	for (cst_crash *crash = g_crashes->list; crash < end; crash++) {
		if (!__atomic_load_n(&crash->ready, __ATOMIC_ACQUIRE) || crash->on_thread != on_thread)
			continue;
		int count = take_same(crash, end);
		if (!timed_out || crash->signum != SIGVTALRM)
			print_crash(crash, count);
		else if (crash->has_backtrace) // Not a crash, it was told to stop
			print_place(crash, count);
		if (crash->has_backtrace)
			cst_bt_print(crash->frames, crash->size);
	}
}

// Every process that could write one has to be dead
void cst_print_crashes(bool timed_out) {
	if (g_crashes == NULL)
		return;
	int used = g_crashes->used < CST_MAX_CRASHES ? g_crashes->used : CST_MAX_CRASHES;
	print_crashes(g_crashes->list + used, timed_out, false);
	print_crashes(g_crashes->list + used, timed_out, true);
	g_crashes->used = 0;
}

/*
 - Signal handlers
 */

// Die from it once the handler returns, so the runner can tell what happened
static void die_from(int signum) {
	signal(signum, SIG_DFL);
	raise(signum);
}

static void on_terminate(int signum) {
	if (getpid() != g_runner) {
		die_from(signum);
		return;
	}
	fprintf(stderr, CST_BRED"❌ CST terminated by signal %i (%s)\n"CST_RES, signum, strsignal(signum));
	_exit(EXIT_FAILURE);
}

// fflush could hang, and what a test printed right before crashing is what matters the most
static void write_pending_stdout(void) {
	static int written = 0;

	if (__sync_lock_test_and_set(&written, 1)) // By another thread
		return;
	ssize_t pending = stdout->_IO_write_ptr - stdout->_IO_write_base;

	if (pending > 0)
		pending = write(stdout->_fileno, stdout->_IO_write_base, pending);
	stdout->_IO_write_ptr = stdout->_IO_write_base; // Valgrind would write it again
}

// Only async-signal-safe functions here, anything else could hang.
// Never inlined, as it counts as one of the frames to skip
__attribute__((noinline))
static bool take_note(int signum) {
	cst_crash *crash = new_crash();

	if (crash == NULL)
		return false;
	crash->signum = signum;
	strncpy(crash->name, CST_TEST_NAME, sizeof(crash->name) - 1);
	crash->on_fork = cst_is_on_fork();
	crash->on_thread = syscall(SYS_gettid) != getpid();
	crash->has_backtrace = CST_DO_BACKTRACE;
	crash->size = 0;
	__atomic_store_n(&crash->ready, true, __ATOMIC_RELEASE);
	cst_set_failed();
	write_pending_stdout();
	// Last, as it crashes too if the memory is too corrupted
	if (CST_DO_BACKTRACE)
		crash->size = cst_bt_capture(crash->frames, 4, true); // Itself, this, the handler and the signal's frame
	return true;
}

static void on_crash(int signum) {
	if (!take_note(signum)) {
		die_from(signum);
		return;
	}
	if (!cst_is_on_test()) // A hook crashed, there is no one else to print it
		cst_print_crashes(false);
	_exit(EXIT_FAILURE);
}

// Every thread gets this one, so it only ends its own. The process ends with the last of them
static void on_timeout(int signum) {
	take_note(signum);
	syscall(SYS_exit, EXIT_FAILURE);
}

// Crashes are handled on their own stack, as a stack overflow leaves no room for it
static void init_stack(void) {
	static char memory[64 * 1024];
	stack_t stack = {0};

	stack.ss_sp = memory;
	stack.ss_size = sizeof(memory);
	sigaltstack(&stack, NULL);
}

static void handle(int signum, void (*handler)(int)) {
	struct sigaction action = {0};

	action.sa_handler = handler;
	action.sa_flags = SA_RESTART | SA_ONSTACK;
	sigfillset(&action.sa_mask);
	sigaction(signum, &action, NULL);
}

void cst_init_sighandler(void) {
	void *addr;

	g_crashes = mmap(NULL, sizeof(cst_crashes), PROT_READ | PROT_WRITE,
		MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (g_crashes == MAP_FAILED) {
		g_crashes = NULL; // The runner still tells which signal killed a test
		return;
	}
	backtrace(&addr, 1); // The first call loads a library, which isn't safe on a handler
	init_stack();
	g_runner = getpid();
	// Crash signals
	handle(SIGABRT, on_crash);
	handle(SIGFPE,  on_crash);
	handle(SIGILL,  on_crash);
	handle(SIGSEGV, on_crash);
	handle(SIGBUS,  on_crash);
	handle(SIGVTALRM, on_timeout);
	// Interruptions / terminations
	handle(SIGINT,  on_terminate);
	handle(SIGTERM, on_terminate);
	handle(SIGQUIT, on_terminate);
	handle(SIGHUP,  on_terminate);
}
