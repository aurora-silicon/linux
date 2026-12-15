// SPDX-License-Identifier: GPL-2.0-only
/* Exercise the Linux W+X ABI using ordinary, unmodified system calls. */
#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../../kselftest.h"

#define RW	(PROT_READ | PROT_WRITE)
#define RWX	(RW | PROT_EXEC)

typedef int (*jit_fn)(void);
typedef void (*store_fn)(uint32_t *, uint32_t);

static sigjmp_buf env;
enum access_type { FETCH, STORE, SELF_STORE };

static void segv(int sig, siginfo_t *info, void *context)
{
	siglongjmp(env, info->si_code);
}

static void emit(uint32_t *p, uint32_t insn)
{
	p[0] = insn;
	p[1] = 0xd65f03c0; /* ret */
	__builtin___clear_cache((char *)p, (char *)(p + 2));
}

static uint32_t mov(unsigned int n)
{
	return 0x52800000 | (n << 5); /* movz w0, #n */
}

static int rewrite(uint32_t *p)
{
	for (int i = 0; i < 1024; i++) {
		emit(p, mov(i));
		if (((jit_fn)p)() != i)
			return 0;
	}
	return 1;
}

static int test_cow(uint32_t *p)
{
	int status;
	pid_t pid;

	emit(p, mov(42));
	pid = fork();
	if (!pid) {
		emit(p, mov(43));
		_exit(((jit_fn)p)() != 43);
	}
	return pid > 0 && waitpid(pid, &status, 0) == pid &&
	       WIFEXITED(status) && !WEXITSTATUS(status) && ((jit_fn)p)() == 42;
}

static int test_fault(uint32_t *p, enum access_type access)
{
	struct sigaction sa = { .sa_sigaction = segv, .sa_flags = SA_SIGINFO };
	struct sigaction old;
	int fault;

	if (sigaction(SIGSEGV, &sa, &old))
		return 0;
	fault = sigsetjmp(env, 1);
	if (!fault) {
		if (access == SELF_STORE)
			((store_fn)p)(p + 2, mov(9));
		else if (access == STORE)
			p[0] = mov(9);
		else
			((jit_fn)p)();
	}
	sigaction(SIGSEGV, &old, NULL);
	return fault == SEGV_ACCERR;
}

int main(int argc, char **argv)
{
	int sprr = argc == 2 && !strcmp(argv[1], "--sprr");
	long size = sysconf(_SC_PAGESIZE);
	struct rusage before, after;
	uint32_t *p, *q;

	ksft_print_header();
	if (argc != 1 && !sprr)
		ksft_exit_fail_msg("usage: %s [--sprr]\n", argv[0]);
	ksft_print_msg("page size: %ld\n", size);
	alarm(15);
	p = mmap(NULL, 2 * size, RWX, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED)
		ksft_exit_skip("RWX mmap unavailable: %m\n");
	ksft_set_plan(sprr ? 7 : 6);
	q = (uint32_t *)((char *)p + size);
	getrusage(RUSAGE_SELF, &before);
	ksft_test_result(rewrite(p), "private RWX rewrite and execute\n");
	getrusage(RUSAGE_SELF, &after);
	ksft_print_msg("minor faults during rewrites: %ld\n",
		       after.ru_minflt - before.ru_minflt);

	emit(q, 0xb9000001); /* str w1, [x0] */
	((store_fn)q)(p, mov(77));
	__builtin___clear_cache((char *)p, (char *)(p + 2));
	ksft_test_result(((jit_fn)p)() == 77, "JIT writes another JIT page\n");
	ksft_test_result(test_cow(p), "private JIT remains private after fork\n");
	ksft_test_result(!mprotect(p, size, PROT_READ | PROT_EXEC) &&
			 test_fault(p, STORE), "RX rejects writes\n");
	ksft_test_result(!mprotect(p, size, RW) && test_fault(p, FETCH) &&
			 !mprotect(p, size, RWX) && rewrite(p),
			 "RW rejects fetch, RWX restores JIT\n");
	if (sprr)
		ksft_test_result(test_fault(q, SELF_STORE),
				 "same-page store raises SEGV_ACCERR instead of looping\n");
	munmap(p, 2 * size);

	p = mmap(NULL, size, RWX, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	ksft_test_result(p != MAP_FAILED && rewrite(p), "shared RWX rewrite and execute\n");
	if (p != MAP_FAILED)
		munmap(p, size);
	ksft_finished();
}
