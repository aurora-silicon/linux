// SPDX-License-Identifier: GPL-2.0-only
/*
 * u4kfuzz: PID 1 for a throwaway guest. Runs two kinds of workers as an
 * ordinary user, at the native and at the 4K user page size:
 *   model: keeps a shadow of every page and checks contents after each step
 *   chaos: threads race random memory calls on one arena
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SET_EXEC_PS 0x41555001
#define SET_DEF_PS 0x41555003
#define PR_SET_VMA_ 0x53564d41
#define MAP_DROPPABLE_ 0x08
#ifndef MADV_POPULATE_READ
#define MADV_POPULATE_READ 22
#define MADV_POPULATE_WRITE 23
#endif
#ifndef MADV_COLD
#define MADV_COLD 20
#define MADV_PAGEOUT 21
#endif
typedef uint64_t u64;
typedef uint32_t u32;

static __thread u64 rs = 88172645463325252ull;
static u64 rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return rs * 2685821657736338717ull >> 16; }
static u64 rn(u64 n) { return n ? rnd() % n : 0; }
static long PS;
static int idx;

static void say(const char *f, ...)
{
	char b[1024]; va_list a; int n = snprintf(b, sizeof(b), "[w%d ps%ld pid%d] ", idx, PS, getpid());

	va_start(a, f); n += vsnprintf(b + n, sizeof(b) - n - 2, f, a); va_end(a);
	b[n++] = '\n'; write(1, b, n);
}
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static __thread sigjmp_buf jb; static __thread volatile int armed; static __thread volatile long fault_addr;
static void onsegv(int s, siginfo_t *i, void *u)
{
	(void)u;
	if (armed) { armed = 0; fault_addr = (long)i->si_addr; siglongjmp(jb, s); }
	signal(s, SIG_DFL);
}
#define TRY(...) ({ int _s = sigsetjmp(jb, 1); if (!_s) { armed = 1; __VA_ARGS__; armed = 0; } _s; })
static void handlers(void)
{
	struct sigaction sa = { .sa_sigaction = onsegv, .sa_flags = SA_SIGINFO | SA_NODEFER };

	sigaction(SIGSEGV, &sa, 0); sigaction(SIGBUS, &sa, 0); signal(SIGPIPE, SIG_IGN);
}

/* ---- model ---- */
#define NP 384
#define NOBJ 128
#define NFILE 256
enum { K_NONE, K_ANON, K_FILE, K_SHM };
struct pg { unsigned char kind, prot, base; int k; u64 tag; };	/* base: private page still shows file page k */
static struct pg M[NP]; static u64 obj[NOBJ]; static char *R; static int ffd, sfd, dfd = -1, scratch_off;
static u64 seq; static char *tmp, *al;
#define FTAG(off4) (0xF17E000000000000ull | (off4))
static char hist[64][96]; static int hn;
#define H(...) snprintf(hist[hn++ & 63], 96, __VA_ARGS__)
static void dumphist(void) { for (int i = hn > 64 ? hn - 64 : 0; i < hn; i++) say("  op %d: %s", i, hist[i & 63]); }

static void fillpg(char *p, u64 tag)
{
	if (!tag) { memset(p, 0, PS); return; }
	for (long i = 0; i < PS; i += 8) *(u64 *)(p + i) = tag + i;
}
static void filepg(char *p, long byteoff) { for (long i = 0; i < PS; i += 8) *(u64 *)(p + i) = FTAG((byteoff + i) >> 12) + ((byteoff + i) & 4095); }
static void expect(char *e, struct pg *m)
{
	if (m->kind == K_FILE && m->base) filepg(e, m->k * PS);
	else fillpg(e, m->kind == K_SHM ? obj[m->k] : m->tag);
}
static int bad;
static void cmp(const char *what, int i, const char *got)
{
	static char *e; if (!e) e = malloc(65536);
	expect(e, &M[i]);
	if (!memcmp(e, got, PS)) return;
	long o = 0; while (e[o] == got[o]) o++; o &= ~7;
	say("MODEL-MISMATCH %s page %d kind %d prot %d base %d k %d tag %llx off %ld got %llx want %llx", what, i, M[i].kind, M[i].prot, M[i].base, M[i].k,
	    (unsigned long long)M[i].tag, o, *(unsigned long long *)(got + o), *(unsigned long long *)(e + o));
	dumphist(); bad = 1; _exit(77);
}
static void check(const char *what, int i)
{
	if (M[i].kind == K_NONE || !(M[i].prot & PROT_READ)) {
		volatile char c; int s = TRY(c = *(volatile char *)(R + i * PS));
		if (!s) { say("MODEL-MISMATCH %s page %d readable, kind %d prot %d", what, i, M[i].kind, M[i].prot); dumphist(); _exit(77); }
		return;
	}
	int s = TRY(memcpy(tmp, R + i * PS, PS));
	if (s) { say("MODEL-MISMATCH %s page %d signal %d kind %d prot %d addr %lx", what, i, s, M[i].kind, M[i].prot, fault_addr); dumphist(); _exit(77); }
	cmp(what, i, tmp);
}
static void setpg(int i, u64 tag)
{
	if (M[i].kind == K_SHM) obj[M[i].k] = tag; else { M[i].tag = tag; M[i].base = 0; }
}
static int writable(int i) { return M[i].kind && (M[i].prot & PROT_WRITE); }
static void die(const char *w, int i) { say("MODEL-MISMATCH %s page %d errno %d kind %d prot %d", w, i, errno, M[i].kind, M[i].prot); dumphist(); _exit(77); }
static int uniform(int a, int n) { for (int i = a; i < a + n; i++) if (!M[i].kind || M[i].kind != M[a].kind || M[i].prot != M[a].prot) return 0; return 1; }
static void fresh(int a, int n)
{
	if (mmap(R + a * PS, n * PS, 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED) { say("fresh mmap %s", strerror(errno)); _exit(0); }
	for (int i = a; i < a + n; i++) M[i] = (struct pg){ .kind = K_ANON, .prot = 3 };
}
static void model_step(int child)
{
	int n = 1 + rn(rn(4) ? 6 : 40), a = rn(NP - n + 1), i = rn(NP), op = rn(27);
	struct iovec l, r; char *A = R + a * PS;

	switch (op) {
	case 0: case 1: case 2:
		for (int j = a; j < a + n; j++) {
			if (!writable(j) || (child && M[j].kind == K_SHM)) continue;
			u64 t = 0xA000000000000000ull | (u64)getpid() << 32 | ++seq << 14;
			if (TRY(fillpg(R + j * PS, t))) die("write fault", j);
			setpg(j, t);
		}
		H("write %d+%d", a, n); break;
	case 3: for (int j = a; j < a + n; j++) check("read", j); break;
	case 4: case 5:
		if (rn(3)) { H("dontneed %d+%d", a, n); if (madvise(A, n * PS, MADV_DONTNEED) && errno != ENOMEM) { fresh(a, n); break; }
			for (int j = a; j < a + n; j++) { if (M[j].kind == K_ANON) M[j].tag = 0; if (M[j].kind == K_FILE) M[j].base = 1; } }
		else { H("pageout %d+%d", a, n); madvise(A, n * PS, MADV_PAGEOUT); }
		break;
	case 6: H("cold/out all"); madvise(R, NP * PS, rn(2) ? MADV_COLD : MADV_PAGEOUT); break;
	case 7: H("munmap %d+%d", a, n); if (!munmap(A, n * PS)) for (int j = a; j < a + n; j++) M[j].kind = K_NONE; break;
	case 8: case 9: H("fresh %d+%d", a, n); fresh(a, n); break;
	case 10: { int k = rn(NFILE * 4096 / PS - 40); H("privfile %d+%d k%d", a, n, k);
		if (mmap(A, n * PS, 3, MAP_PRIVATE | MAP_FIXED, ffd, k * PS) == MAP_FAILED) { fresh(a, n); break; }
		for (int j = 0; j < n; j++) M[a + j] = (struct pg){ .kind = K_FILE, .prot = 3, .base = 1, .k = k + j }; break; }
	case 11: { int k = rn(NOBJ - 40); H("shm %d+%d k%d", a, n, k);
		if (mmap(A, n * PS, 3, MAP_SHARED | MAP_FIXED, sfd, k * PS) == MAP_FAILED) { fresh(a, n); break; }
		for (int j = 0; j < n; j++) M[a + j] = (struct pg){ .kind = K_SHM, .prot = 3, .k = k + j }; break; }
	case 12: case 13: { int p = rn(3) ? 3 : rn(2) ? 1 : 0; H("mprotect %d+%d %d", a, n, p); int full = 1;
		for (int j = a; j < a + n; j++) if (!M[j].kind) full = 0;
		if (!full) break; if (mprotect(A, n * PS, p)) { if (errno == ENOMEM) { say("mprotect enomem"); _exit(0); } die("mprotect", a); }
		for (int j = a; j < a + n; j++) M[j].prot = p; break; }
	case 14: case 15: case 16: { int b = rn(NP - n + 1); if (!uniform(a, n) || (b < a + n && a < b + n)) break;
		int du = M[a].kind == K_ANON && !rn(3); H("mremap %d+%d -> %d du%d", a, n, b, du);
		void *q = mremap(A, n * PS, n * PS, MREMAP_MAYMOVE | MREMAP_FIXED | (du ? 4 : 0), R + b * PS);
		if (q == MAP_FAILED) { H(" failed %d", errno); fresh(a, n); fresh(b, n); break; }
		for (int j = 0; j < n; j++) { M[b + j] = M[a + j]; if (du) { M[a + j].tag = 0; } else M[a + j].kind = K_NONE; }
		break; }
	case 17: l = (struct iovec){ tmp, PS }; r = (struct iovec){ R + i * PS, PS };
		if (!M[i].kind || !(M[i].prot & 1)) break; H("pvm_readv %d", i);
		if (process_vm_readv(getpid(), &l, 1, &r, 1, 0) != PS) die("pvm_readv", i);
		cmp("pvm_readv", i, tmp); break;
	case 18: if (!writable(i) || (child && M[i].kind == K_SHM)) break;
		{ u64 t = 0xB000000000000000ull | (u64)getpid() << 32 | ++seq << 14; long o = rn(PS / 8) * 8; fillpg(tmp, t); H("pvm_writev %d split %ld", i, o);
		struct iovec L[2] = { { tmp, o }, { tmp + o, PS - o } }; r = (struct iovec){ R + i * PS, PS };
		if (process_vm_writev(getpid(), L, 2, &r, 1, 0) != PS) die("pvm_writev", i); setpg(i, t); break; }
	case 19: if (!writable(i) || (child && M[i].kind == K_SHM) || M[i].kind == K_SHM) break;
		{ int k = rn(NFILE * 4096 / PS); int d = dfd >= 0 && rn(2); H("%s read %d k%d", d ? "direct" : "file", i, k);
		if (pread(d ? dfd : ffd, R + i * PS, PS, k * PS) != PS) die("pread", i);
		/* now a private page equal to file page k */
		if (M[i].kind == K_ANON) { filepg(tmp, k * PS); if (memcmp(tmp, R + i * PS, PS)) die("pread data", i); u64 t = 0xC000000000000000ull | ++seq << 14; fillpg(R + i * PS, t); setpg(i, t); }
		else { filepg(tmp, k * PS); if (memcmp(tmp, R + i * PS, PS)) die("pread data", i); u64 t = 0xC000000000000000ull | ++seq << 14; fillpg(R + i * PS, t); setpg(i, t); }
		break; }
	case 20: if (dfd < 0 || !M[i].kind || !(M[i].prot & 1) || child) break;
		{ long o = 8 * 1048576 + scratch_off; H("direct write %d", i); if (pwrite(dfd, R + i * PS, PS, o) != PS) die("dio write", i);
		
		if (pread(dfd, al, PS, o) != PS) die("dio readback", i); cmp("dio", i, al); break; }
	case 21: { int p[2]; if (!M[i].kind || !(M[i].prot & 1) || pipe(p)) break; l = (struct iovec){ R + i * PS, PS }; H("vmsplice %d", i);
		fcntl(p[1], F_SETPIPE_SZ, 65536); long g = vmsplice(p[1], &l, 1, SPLICE_F_NONBLOCK); if (g == PS) { long t = 0; while (t < PS) { long x = read(p[0], tmp + t, PS - t); if (x <= 0) break; t += x; } cmp("vmsplice", i, tmp); }
		else if (g < 0 && errno != ENOMEM && errno != EAGAIN) die("vmsplice", i);
		close(p[0]); close(p[1]); break; }
	case 22: H("advice %d+%d", a, n); { int v[] = { MADV_HUGEPAGE, MADV_NOHUGEPAGE, MADV_MERGEABLE, MADV_UNMERGEABLE, 25, MADV_WILLNEED, MADV_POPULATE_READ, MADV_POPULATE_WRITE, MADV_DONTFORK, MADV_DOFORK };
		int v1 = v[rn(8)]; if (v1 == MADV_HUGEPAGE || v1 == 25) madvise(R, NP * PS, v1); else madvise(A, n * PS, v1); } break;
	case 23: H("mlock %d+%d", a, n); if (rn(2)) mlock(A, n * PS); else munlock(R, NP * PS); break;
	case 24: { if (child) break; int k = rn(NOBJ - 8), c = 1 + rn(8); H("punch %d+%d", k, c); if (!fallocate(sfd, 3, k * PS, c * PS)) for (int j = k; j < k + c; j++) obj[j] = 0;
		int q = rn(NOBJ); if (pread(sfd, tmp, PS, q * PS) != PS) die("shm pread", 0); static char *e; if (!e) e = malloc(65536); fillpg(e, obj[q]); if (memcmp(e, tmp, PS)) die("shm pread data", q); break; }
	case 25: { int m = open("/proc/self/mem", O_RDWR); if (m < 0 || !M[i].kind) { close(m); break; } H("proc mem %d", i);
		long g = pread(m, tmp, PS, (long)(R + i * PS)); if (g == PS) cmp("procmem", i, tmp);	/* FOLL_FORCE: PROT_NONE reads too */
		close(m); break; }
	case 26: { if (child) break; H("fork"); fflush(0); int lin = rn(2); pid_t p = fork(); if (p < 0) break;
		if (!p) { rs ^= getpid() * 0x9E3779B97F4A7C15ull; int st = rn(lin ? 120 : 20);
			/* shared pages may change under us: drop them from the model */
			for (int j = 0; j < NP; j++) if (M[j].kind == K_SHM) { munmap(R + j * PS, PS); M[j].kind = K_NONE; }
			H("child"); while (st--) { model_step(1); for (int j = 0; j < NP; j++) if (M[j].kind == K_SHM) { munmap(R + j * PS, PS); M[j].kind = K_NONE; } }
			for (int j = 0; j < NP; j++) check("child end", j); _exit(0); }
		if (!lin) { int s; waitpid(p, &s, 0); if (WIFSIGNALED(s) && WTERMSIG(s) != SIGKILL) say("model child signal %d", WTERMSIG(s)); if (WIFEXITED(s) && WEXITSTATUS(s) == 77) { say("child failed; parent history"); dumphist(); } }
		break; }
	}
}
static void mkfile(int fd) { char *b = malloc(65536); for (long k = 0; k < NFILE * 4096 / PS; k++) { filepg(b, k * PS); if (pwrite(fd, b, PS, k * PS) != PS) say("mkfile %d", errno); } free(b); }
static void model(double end)
{
	u64 it = 0; char nm[64];

	/* before R exists: a later mmap without MAP_FIXED would land in a hole of R */
	al = mmap(0, 65536, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); mlock(al, 65536);
	tmp = aligned_alloc(65536, 65536);
	snprintf(nm, sizeof(nm), idx & 1 ? "/e/f%d" : "/w/f%d", idx); ffd = open(nm, O_RDWR | O_CREAT | O_TRUNC, 0600); if (ffd < 0) { say("open %s %d", nm, errno); return; } mkfile(ffd);
	sfd = memfd_create("s", 0); ftruncate(sfd, NOBJ * PS);
	dfd = open("/dev/raw0", O_RDWR | O_DIRECT); scratch_off = idx * 65536;
	R = mmap(0, (NP + 64) * PS, 0, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0); R += (rn(32) + 16) * PS;
	munmap(R, NP * PS); fresh(0, NP);
	while (now() < end) {
		model_step(0); it++;
		if (!(it & 255)) { for (int j = 0; j < NP; j++) check("sweep", j); int s; pid_t p; while ((p = waitpid(-1, &s, WNOHANG)) > 0) if (WIFSIGNALED(s) && WTERMSIG(s) != SIGKILL) say("model child signal %d", WTERMSIG(s)); }
	}
	say("model done %llu steps", (unsigned long long)it);
}

/* ---- chaos ---- */
#define AR (24l << 20)
static char *C; static int cfd[4], uffd = -1, ring = -1, ppipe[2]; static double cend; static volatile int sib;
static __thread char last[160];
static long pg(void) { return PS == 16384 && rn(8) == 0 ? 4096 : PS; }
static char *ca(void) { return C + rn(AR / PS / (rn(3) ? 40 : 1)) * PS + (rn(12) ? 0 : rn(PS)); }
static long cl(void) { switch (rn(8)) { case 0: return rn(4096) + 1; case 1: return 16384 * (1 + rn(8)); case 2: return 2l << 20; case 3: return 32l << 10; default: return PS * (1 + rn(12)); } }
static void rdfile(const char *f) { char b[8192]; int fd = open(f, O_RDONLY); if (fd < 0) return; int n = 40; lseek(fd, 0, 0); while (n-- && read(fd, b, 1 + rn(sizeof(b))) > 0); close(fd); }

struct uapi { u64 api, features, ioctls; }; struct urng { u64 s, l; }; struct ureg { struct urng r; u64 mode, ioctls; };
struct ucopy { u64 dst, src, len, mode; int64_t res; }; struct uzero { struct urng r; u64 mode; int64_t res; }; struct uwp { struct urng r; u64 mode; };
#define UIO(n, t) _IOWR(0xAA, n, t)
static void uf(void)
{
	char *a = (char *)((long)ca() & ~(PS - 1)), *b = (char *)((long)ca() & ~(PS - 1)); long n = PS * (1 + rn(16));

	switch (rn(8)) {
	case 0: { struct ureg r = { { (long)a, n }, 1 + rn(7), 0 }; ioctl(uffd, UIO(0, struct ureg), &r); break; }
	case 1: { struct urng r = { (long)a, n }; ioctl(uffd, _IOR(0xAA, 1, struct urng), &r); break; }
	case 2: { struct urng r = { (long)a, n }; ioctl(uffd, _IOR(0xAA, 2, struct urng), &r); break; }
	case 3: { struct ucopy c = { (long)a, (long)b, n, rn(4), 0 }; ioctl(uffd, UIO(3, struct ucopy), &c); break; }
	case 4: { struct uzero c = { { (long)a, n }, rn(2), 0 }; ioctl(uffd, UIO(4, struct uzero), &c); break; }
	case 5: { struct ucopy c = { (long)a, (long)b, n, rn(4), 0 }; ioctl(uffd, UIO(5, struct ucopy), &c); break; }
	case 6: { struct uwp c = { { (long)a, n }, rn(4) }; ioctl(uffd, UIO(6, struct uwp), &c); break; }
	case 7: { struct uzero c = { { (long)a, n }, rn(4), 0 }; ioctl(uffd, UIO(7 + rn(2), struct uzero), &c); break; }
	}
}
static void *ufserver(void *x)
{
	char m[32 * 16]; (void)x; rs ^= 0x1234567; handlers();
	for (;;) {
		struct pollfd p = { uffd, POLLIN, 0 }; if (poll(&p, 1, 200) <= 0) continue;
		long n = read(uffd, m, sizeof(m));
		for (long i = 0; i + 32 <= n; i += 32) if (m[i] == 0x12) {
			long a = *(u64 *)(m + i + 16) & ~(PS - 1); struct uzero z = { { a, PS }, 0, 0 }; struct urng r = { a, PS }; struct uwp w = { { a, PS }, 0 };
			if (ioctl(uffd, UIO(4, struct uzero), &z)) { ioctl(uffd, UIO(6, struct uwp), &w); ioctl(uffd, _IOR(0xAA, 1, struct urng), &r); ioctl(uffd, _IOR(0xAA, 2, struct urng), &r); }
		}
	}
	return 0;
}
/* io_uring, raw */
static void uring(void)
{
	static u32 p[30]; u32 *P = p; static char *sq, *sqe; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;

	if (pthread_mutex_trylock(&mu)) return;
	if (ring < 0) { memset(p, 0, sizeof(p)); p[2] = rn(3) ? 0 : 1 << 14 /* NO_MMAP */; if (p[2]) { *(u64 *)(P + 16 + 2 + 0) = 0; }
		p[2] = 0; ring = syscall(__NR_io_uring_setup, 8, p); if (ring < 0) goto out;
		sq = mmap(0, 65536, 3, MAP_SHARED | (rn(2) ? MAP_POPULATE : 0), ring, 0); sqe = mmap(0, 65536 > PS ? PS : 65536, 3, MAP_SHARED, ring, 0x10000000); }
	if (rn(3) == 0) { struct iovec v[8]; int n = 1 + rn(8); for (int i = 0; i < n; i++) v[i] = (struct iovec){ ca(), cl() }; syscall(__NR_io_uring_register, ring, 1, 0, 0); syscall(__NR_io_uring_register, ring, 0, v, n); goto out; }
	if (rn(12) == 0) { if (sq != MAP_FAILED) munmap(sq, 65536); if (sqe != MAP_FAILED) munmap(sqe, PS); close(ring); ring = -1; goto out; }
	if (rn(8) == 0) { mremap(sq, 65536, 65536, 3, (long)(C + rn(AR / PS) * PS)); goto out; }
	if (sq == MAP_FAILED || sqe == MAP_FAILED) goto out;
	TRY({ u32 *tail = (u32 *)(sq + P[11]), *arr = (u32 *)(sq + P[16]); u32 t = *tail; char *e = sqe; memset(e, 0, 64);
		int ops[] = { 22, 23, 4, 5, 0, 1, 25, 24 }; e[0] = ops[rn(8)]; struct iovec *iv = (struct iovec *)ca();
		*(int *)(e + 4) = cfd[rn(4)]; *(u64 *)(e + 8) = rn(64) * 4096; *(u64 *)(e + 16) = e[0] < 2 ? (long)iv : (long)ca(); *(u32 *)(e + 24) = e[0] < 2 ? 1 : e[0] == 25 ? rn(26) : cl(); *(short *)(e + 40) = rn(8);
		if (e[0] == 25) *(u64 *)(e + 8) = cl(); if (e[0] == 24) e[0] = 0;
		arr[t & 7] = 0; __atomic_store_n(tail, t + 1, __ATOMIC_RELEASE); });
	syscall(__NR_io_uring_enter, ring, 1, 0, 1, 0, 0);
	TRY({ u32 *h = (u32 *)(sq + P[20]), *t = (u32 *)(sq + P[21]); *h = *t; });
out:
	pthread_mutex_unlock(&mu);
}
static void self(const char *mode, int ps, int uid)
{
	char a[32], b[32]; snprintf(a, 32, "%d", idx); snprintf(b, 32, "%llu", (unsigned long long)rnd()); (void)uid;
	prctl(SET_EXEC_PS, ps, 0, 0, 0); char *big = 0; if (rn(3) == 0) { long n = rn(120000) + 1; big = malloc(n + 1); if (big) { memset(big, 'x', n); big[n] = 0; } }
	char *av[] = { "/init", (char *)mode, a, b, big, 0 }; execv("/init", av); _exit(3);
}
static void chaos_op(void)
{
	static const int adv[] = { 0, 1, 2, 3, 4, 4, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 21, 22, 23, 24, 25, 102, 103 };
	char *a = ca(), *b = ca(); long n = cl(), op = rn(46); int fd = cfd[rn(4)];

	snprintf(last, sizeof(last), "op %ld a %lx b %lx n %lx", op, (long)a, (long)b, n);
	switch (op) {
	case 0: case 1: case 2: { int f = (rn(2) ? MAP_PRIVATE : MAP_SHARED) | MAP_FIXED; if (rn(2)) f |= MAP_ANONYMOUS; if (!rn(6)) f |= MAP_POPULATE; if (!rn(12)) f |= MAP_LOCKED; if (!rn(8)) f |= MAP_NORESERVE; if (!rn(20)) f |= MAP_GROWSDOWN;
		if (!rn(30)) f = (f & ~3) | MAP_DROPPABLE_; mmap((char *)((long)a & ~(PS - 1)), n, rn(4) ? 3 : rn(8), f, f & MAP_ANONYMOUS ? -1 : fd, rn(256) * pg()); break; }
	case 3: munmap((char *)((long)a & ~(PS - 1)), n); break;
	case 4: case 5: mremap((char *)((long)a & ~(PS - 1)), rn(10) ? n : 0, rn(2) ? n : cl(), rn(8), (long)b & ~(PS - 1)); break;
	case 6: case 7: mprotect((char *)((long)a & ~(PS - 1)), n, rn(3) ? 3 : rn(8)); break;
	case 8: case 9: case 10: case 11: madvise((char *)((long)a & ~(PS - 1)), n, adv[rn(sizeof(adv) / sizeof(*adv))]); break;
	case 12: case 13: case 14: case 15: TRY(for (long i = 0; i < n; i += 512) { if (rn(3)) a[i] = i; else (void)*(volatile char *)(a + i); }); break;
	case 16: rn(2) ? mlock(a, n) : rn(3) ? munlock(C, AR) : (rn(9) ? munlockall() : mlockall(1 + rn(7))); break;
	case 17: { char v[1024]; mincore((char *)((long)a & ~(PS - 1)), n > 1024 * PS ? PS : n, v); break; }
	case 18: msync((char *)((long)a & ~(PS - 1)), n, rn(7)); break;
	case 19: { struct iovec l[2] = { { a, n }, { b, cl() } }, r[2] = { { ca(), cl() }, { ca(), cl() } }; pid_t t = rn(2) || !sib ? getpid() : sib; rn(2) ? process_vm_readv(t, l, 2, r, 2, 0) : process_vm_writev(t, l, 2, r, 2, 0); break; }
	case 20: { static const char *f[] = { "maps", "smaps", "smaps_rollup", "numa_maps", "stat", "statm", "status", "pagemap", "cmdline", "environ", "auxv", "oom_score", "ksm_stat", "ksm_merging_pages", "limits", "map_files", "arch_status" }; char x[64]; snprintf(x, 64, "/proc/%d/%s", rn(2) && sib ? sib : getpid(), f[rn(17)]); rdfile(x); break; }
	case 21: { char x[64]; snprintf(x, 64, "/proc/%d/mem", rn(2) && sib ? sib : getpid()); int m = open(x, O_RDWR); if (m >= 0) { rn(2) ? pread(m, b, n, (long)a) : pwrite(m, b, n, (long)a); close(m); } break; }
	case 22: { int m = open("/proc/self/pagemap", O_RDONLY); if (m >= 0) { u64 v[64]; pread(m, v, sizeof(v), (long)a / PS * 8); u64 g[12] = { 96, rn(4), (long)a & ~(PS - 1), ((long)a & ~(PS - 1)) + n, 0, (long)b, rn(64), rn(64), rn(256), rn(256), rn(256), rn(256) }; ioctl(m, _IOC(3, 'f', 16, 96), g); close(m); } break; }
	case 23: { int m = open("/proc/self/clear_refs", O_WRONLY); char c = '1' + rn(5); if (m >= 0) { write(m, &c, 1); close(m); } break; }
	case 24: case 25: if (uffd >= 0) uf(); break;
	case 26: { struct timespec t = { 0, 200000 }; int f = rn(2) ? 128 : 0; u32 *q = (u32 *)((long)a & ~3); int o = rn(6); TRY(*(volatile u32 *)q);
		if (o == 0) syscall(__NR_futex, q, FUTEX_WAIT | f, 0, &t, 0, 0); else if (o == 1) syscall(__NR_futex, q, FUTEX_WAKE | f, 100, 0, 0, 0); else if (o == 2) syscall(__NR_futex, q, FUTEX_REQUEUE | f, 1, 100, (u32 *)((long)b & ~3), 0);
		else if (o == 3) syscall(__NR_futex, q, FUTEX_LOCK_PI | f, 0, &t, 0, 0); else if (o == 4) syscall(__NR_futex, q, FUTEX_WAKE_OP | f, 1, 1, (u32 *)((long)b & ~3), rnd()); else syscall(__NR_futex, q, FUTEX_UNLOCK_PI | f, 0, 0, 0, 0); break; }
	case 27: case 28: uring(); break;
	case 29: case 30: { struct iovec v[2] = { { a, n }, { b, PS } }; vmsplice(ppipe[1], v, 2, SPLICE_F_NONBLOCK | (rn(3) ? 0 : 8)); char x[16384]; loff_t o = rn(64) * 4096;
		switch (rn(4)) { case 0: read(ppipe[0], a, n); break; case 1: splice(ppipe[0], 0, fd, &o, n, SPLICE_F_NONBLOCK | rn(2)); break; case 2: vmsplice(ppipe[0], v, 1, SPLICE_F_NONBLOCK); break; default: splice(fd, &o, ppipe[1], 0, n, SPLICE_F_NONBLOCK); read(ppipe[0], x, sizeof(x)); } break; }
	case 31: { long o = rn(256) * 512; rn(2) ? pread(fd, a, n, o) : pwrite(fd, a, n, o); break; }
	case 32: { int d = open("/dev/raw0", O_RDWR | O_DIRECT); long A = (long)a & ~511, N = (n + 511) & ~511; if (d >= 0) { rn(3) ? pread(d, (void *)A, N, rn(1024) * 4096) : pwrite(d, (void *)A, N, (12l << 20) + rn(512) * 4096); close(d); } break; }
	case 33: { int id = shmget(IPC_PRIVATE, 65536 * (1 + rn(4)), IPC_CREAT | 0600); if (id >= 0) { void *p = shmat(id, rn(2) ? (void *)((long)a & ~(PS - 1)) : 0, rn(2) ? SHM_REMAP | SHM_RND : rn(2) ? SHM_RDONLY : 0); shmctl(id, IPC_RMID, 0); if (p != (void *)-1) { TRY(*(volatile char *)p = 1); if (rn(3)) shmdt(p); } } break; }
	case 34: syscall(__NR_remap_file_pages, (long)a & ~(PS - 1), n, 0, rn(64), rn(2) ? 0x10000 : 0); break;
	case 35: { u64 m = 1; int st[64]; void *pp[64]; for (int i = 0; i < 64; i++) pp[i] = ca(); if (rn(2)) syscall(__NR_mbind, (long)a & ~(PS - 1), n, rn(6), rn(4) ? &m : 0, rn(65), rn(4)); else { int nd[64] = { 0 }; syscall(__NR_move_pages, 0, 1 + rn(64), pp, rn(2) ? nd : 0, st, 2); } break; }
	case 36: ftruncate(cfd[rn(2)], rn(300) * 4096 + (rn(3) ? 0 : rn(4096))); break;
	case 37: fallocate(cfd[rn(2)], rn(2) ? 3 : rn(2), rn(200) * 4096 + (rn(4) ? 0 : rn(4096)), cl()); break;
	case 38: { pid_t p = fork(); if (!p) { alarm(4); rs ^= getpid() * 0x9E3779B97F4A7C15ull; int k = rn(30); while (k--) { long s = rs; (void)s; int o = rn(8); if (o < 5) { char *q = ca(); long N = cl(); TRY(for (long i = 0; i < N; i += 1024) q[i]++); } else if (o == 5) munmap((char *)((long)ca() & ~(PS - 1)), cl()); else madvise((char *)((long)ca() & ~(PS - 1)), cl(), adv[rn(25)]); }
			switch (rn(6)) { case 0: signal(SIGSEGV, SIG_DFL); *(volatile int *)8 = 1; break; case 1: self("nop", rn(2) ? 4096 : 16384, 0); break; } _exit(0); }
		if (p > 0) { if (rn(2)) { int s; if (rn(2)) kill(p, SIGKILL); waitpid(p, &s, 0); } else sib = p; } break; }
	case 39: { pid_t p = fork(); if (!p) { alarm(3); ptrace(PTRACE_TRACEME, 0, 0, 0); raise(SIGSTOP); TRY(*a = 1); _exit(0); }
		if (p > 0) { int s; waitpid(p, &s, __WALL); for (int i = 0; i < 6; i++) { ptrace(PTRACE_PEEKDATA, p, ca(), 0); ptrace(PTRACE_POKEDATA, p, ca(), rnd()); } char x[8192]; struct iovec v = { x, sizeof(x) }; ptrace(PTRACE_GETREGSET, p, (void *)(long)(rn(2) ? 1 : 0x400 + rn(20)), &v); ptrace(PTRACE_KILL, p, 0, 0); kill(p, SIGKILL); waitpid(p, &s, __WALL); } break; }
	case 40: { unsigned long v[] = { PR_SET_VMA_, 67, 41, 0x4d4d444c, 0x7F1DBB0, SET_EXEC_PS, SET_DEF_PS }; int k = rn(7); if (k == 0) prctl(v[0], 0, (long)a & ~(PS - 1), n, rn(2) ? "nm" : 0); else if (k < 3) prctl(v[k], rn(2), 0, 0, 0); else prctl(v[k], k == 4 ? 0 : k == 3 ? rn(3) : rn(2) ? 4096 : 16384 * rn(3), 0, 0, 0); break; }
	case 41: { static __thread int pf = -1; struct { u32 t, s; u64 c, x[14]; } at = { 1, 128, 0, { 0 } }; at.x[0] = 0; at.x[1] = 0; at.x[3] = 1 | 1 << 5 | 1 << 6; if (pf < 0) pf = syscall(__NR_perf_event_open, &at, 0, -1, -1, 0); else { void *p = mmap(rn(2) ? (void *)((long)a & ~(PS - 1)) : 0, PS * (1 + (1 << rn(4))), 3, MAP_SHARED | (rn(2) ? MAP_FIXED : 0), pf, 0); (void)p; if (!rn(3)) { close(pf); pf = -1; } } break; }
	case 42: { int s = syscall(447, 0); if (s >= 0) { ftruncate(s, 65536); void *p = mmap((void *)((long)a & ~(PS - 1)), 65536, 3, MAP_SHARED | MAP_FIXED, s, 0); if (p != MAP_FAILED) TRY(memset(p, 1, 65536)); close(s); } break; }
	case 43: sbrk(rn(2) ? cl() : 0); break;
	case 44: { int sv[2]; if (!socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) { int one = 1; setsockopt(sv[0], 1, 60, &one, 4); send(sv[0], a, n, MSG_DONTWAIT | (rn(2) ? 0x4000000 : 0)); recv(sv[1], b, n, MSG_DONTWAIT); close(sv[0]); close(sv[1]); } break; }
	case 45: { u64 q[13] = { 104, rn(64), (long)a }; char nm[256]; int m = open("/proc/self/maps", O_RDONLY); q[10] = (u64)(rn(2) ? 256 : 0); q[11] = (u64)(long)nm; if (m >= 0) { ioctl(m, _IOC(3, 'f', 17, 104), q); close(m); } break; }
	}
}
static void *chaos_thr(void *x)
{
	stack_t ss = { malloc(65536), 0, 65536 }; rs ^= (u64)(long)x * 0x9E3779B97F4A7C15ull; handlers(); sigaltstack(&ss, 0);
	while (now() < cend) { chaos_op(); if (!rn(50)) { int s; while (waitpid(-1, &s, WNOHANG) > 0); } }
	return 0;
}
static void chaos(double end)
{
	pthread_t t[4]; char nm[64]; int nt = 1 + rn(4);

	cend = end; cfd[0] = memfd_create("c0", 2); cfd[1] = memfd_create("c1", 2); snprintf(nm, 64, "/w/c%d", idx); cfd[2] = open(nm, O_RDWR | O_CREAT, 0600); cfd[3] = open("/e/c", O_RDWR | O_CREAT, 0666);
	for (int i = 0; i < 4; i++) ftruncate(cfd[i], 1 << 20);
	C = mmap(0, AR + (4 << 20), 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0); C = (char *)(((long)C + (2 << 20) - 1) & ~((2l << 20) - 1)); pipe2(ppipe, O_NONBLOCK); fcntl(ppipe[1], F_SETPIPE_SZ, 1 << 18);
	uffd = syscall(__NR_userfaultfd, O_CLOEXEC | O_NONBLOCK | 1); if (uffd >= 0) { struct uapi u = { 0xAA, rn(2) ? 0 : 0x1fff8 & ~0x46, 0 }; if (ioctl(uffd, UIO(0x3F, struct uapi), &u)) { close(uffd); uffd = -1; } }
	pthread_t us; if (uffd >= 0) pthread_create(&us, 0, ufserver, 0);
	for (int i = 0; i < nt; i++) pthread_create(&t[i], 0, chaos_thr, (void *)(long)(i + 1));
	for (int i = 0; i < nt; i++) pthread_join(t[i], 0);
	_exit(0);
}

/* ---- init ---- */
static void put(const char *f, const char *v) { int fd = open(f, O_WRONLY); if (fd < 0 || write(fd, v, strlen(v)) < 0) say("put %s: %s", f, strerror(errno)); if (fd >= 0) close(fd); }
static long memval(const char *k) { char b[4096]; int fd = open("/proc/meminfo", O_RDONLY); long n = read(fd, b, 4095); close(fd); b[n > 0 ? n : 0] = 0; char *p = strstr(b, k); return p ? atol(p + strlen(k)) : -1; }
static long arg(const char *k, long d) { char b[4096]; int fd = open("/proc/cmdline", O_RDONLY); long n = read(fd, b, 4095); close(fd); b[n > 0 ? n : 0] = 0; char *p = strstr(b, k); return p ? atol(p + strlen(k)) : d; }

int main(int c, char **v)
{
	PS = sysconf(_SC_PAGESIZE);
	if (c >= 3 && getpid() != 1) {
		idx = atoi(v[2]); rs ^= strtoull(v[3], 0, 0) * 0x9E3779B97F4A7C15ull; for (int i = 0; i < 9; i++) rnd(); handlers();
		if (!strcmp(v[1], "nop")) return 0;
		double e = now() + (v[1][0] == 'm' ? 60 : 10 + rn(30)); v[1][0] == 'm' ? model(e) : chaos(e); return 0;
	}
	mkdir("/proc", 0755); mkdir("/sys", 0755); mkdir("/dev", 0755); mkdir("/w", 0777); mkdir("/e", 0777); mkdir("/cg", 0755);
	mount("proc", "/proc", "proc", 0, 0); mount("sysfs", "/sys", "sysfs", 0, 0); mount("dev", "/dev", "devtmpfs", 0, 0); mount("tmp", "/w", "tmpfs", 0, "mode=0777,size=200m"); mount("debugfs", "/sys/kernel/debug", "debugfs", 0, 0);
	for (char d = 'a'; d <= 'c'; d++) { char x[64], b[64] = { 0 }; int mj, mn; long sz; snprintf(x, 64, "/sys/block/vd%c/size", d); int f = open(x, O_RDONLY); if (f < 0) continue; read(f, b, 63); close(f); sz = atol(b) >> 11;
		snprintf(x, 64, "/sys/block/vd%c/dev", d); f = open(x, O_RDONLY); memset(b, 0, 64); read(f, b, 63); close(f); if (sscanf(b, "%d:%d", &mj, &mn) != 2) continue;
		mknod(sz == 256 ? "/dev/swp0" : sz == 64 ? "/dev/raw0" : "/dev/ext0", S_IFBLK | 0600, makedev(mj, mn)); }
	int con = open("/dev/console", O_RDWR); if (con >= 0) { dup2(con, 0); dup2(con, 1); dup2(con, 2); }
	if (mount("/dev/ext0", "/e", "ext4", 0, 0)) say("ext4: %s", strerror(errno)); chmod("/e", 0777);
	if (mount("cg", "/cg", "cgroup2", 0, 0)) say("cg2: %s", strerror(errno));
	if (swapon("/dev/swp0", 0)) say("swapon: %s", strerror(errno));
	put("/proc/sys/kernel/core_pattern", "/w/core"); put("/proc/sys/vm/overcommit_memory", "1"); put("/proc/sys/vm/max_map_count", "65530"); put("/proc/sys/debug/exception-trace", "1");
	put("/sys/kernel/mm/ksm/run", "1"); put("/sys/kernel/mm/ksm/sleep_millisecs", "20"); put("/sys/kernel/mm/ksm/pages_to_scan", "500");
	put("/sys/kernel/mm/transparent_hugepage/enabled", arg("u.thp=", 0) ? "always" : "madvise"); put("/sys/kernel/mm/transparent_hugepage/khugepaged/scan_sleep_millisecs", "100"); put("/sys/kernel/mm/transparent_hugepage/khugepaged/alloc_sleep_millisecs", "100");
	put("/cg/cgroup.subtree_control", "+memory +pids"); chmod("/dev/raw0", 0666);
	{ int d = open("/dev/raw0", O_RDWR); if (d >= 0) { mkfile(d); fsync(d); close(d); } }
	long lim = arg("u.min=", 20) * 60, seed = arg("u.seed=", 1), nw = arg("u.nw=", 6), onlym = arg("u.model=", 2), ps4 = arg("u.ps=", 0); double t0 = now(), last_r = t0; rs ^= seed * 0x9E3779B97F4A7C15ull; for (int i = 0; i < 9; i++) rnd();
	say("start seed %ld nw %ld lim %ld", seed, nw, lim); pid_t w[32] = { 0 }; u64 runs = 0; double st[32], kt[32] = { 0 };
	while (now() - t0 < lim) {
		for (int i = 0; i < nw; i++) if (!w[i]) {
			u64 s = rnd(); char g[64], x[64]; snprintf(g, 64, "/cg/w%d", i); mkdir(g, 0755);
			snprintf(x, 64, "%s/memory.max", g); put(x, i & 1 ? "24M" : "64M"); snprintf(x, 64, "%s/pids.max", g); put(x, "60"); runs++; st[i] = now();
			pid_t p = fork(); if (!p) { char n[32]; snprintf(n, 32, "%d", getpid()); snprintf(x, 64, "%s/cgroup.procs", g); put(x, n); setsid(); rs = s | 1; rnd(); idx = i;
				struct rlimit r = { 8 << 20, 64 << 20 }; setrlimit(RLIMIT_CORE, &r); r.rlim_cur = r.rlim_max = 4 << 20; setrlimit(RLIMIT_MEMLOCK, &r); setgid(1000); setuid(1000); prctl(PR_SET_DUMPABLE, 1);
				int m = onlym == 2 ? i % 3 == 0 : onlym; int ps = ps4 ? ps4 : (rn(4) ? 4096 : 16384); if (rn(4) == 0) prctl(SET_DEF_PS, 4096, 0, 0, 0); self(m ? "model" : "chaos", ps, 0); }
			w[i] = p; kt[i] = 0; }
		int s; pid_t p; while ((p = waitpid(-1, &s, WNOHANG)) > 0) for (int i = 0; i < nw; i++) if (w[i] == p) { w[i] = 0; char x[64]; snprintf(x, 64, "/cg/w%d/cgroup.kill", i); put(x, "1");
			if (WIFSIGNALED(s) && WTERMSIG(s) != SIGKILL) say("worker %d signal %d", i, WTERMSIG(s)); }
		for (int i = 0; i < nw; i++) if (w[i]) { char x[64], b[4096]; double n = now();
			if (!kt[i] && n - st[i] > 150) { say("worker %d slow, killing", i); snprintf(x, 64, "/cg/w%d/cgroup.kill", i); put(x, "1"); kt[i] = n; }
			else if (kt[i] > 0 && n - kt[i] > 90) { say("STUCK worker %d pid %d, 90 s after SIGKILL", i, w[i]); snprintf(x, 64, "/proc/%d/stack", w[i]); int f = open(x, O_RDONLY); long c = f < 0 ? -1 : read(f, b, 4095); if (c > 0) write(1, b, c); if (f >= 0) close(f); kt[i] = 1e18; } }
		if (now() - last_r > 5) { last_r = now(); unlink("/w/core"); int k = rn(6); if (k == 0) put("/proc/sys/vm/compact_memory", "1"); if (k == 1) put("/proc/sys/vm/drop_caches", "3"); if (k == 2) put("/sys/kernel/mm/ksm/run", rn(3) ? "1" : "2");
			if (rn(6) == 0) say("t %.0f runs %llu free %ld slab-unrecl %ld swapfree %ld pt %ld commit %ld anon %ld", now() - t0, (unsigned long long)runs, memval("MemAvailable:"), memval("SUnreclaim:"), memval("SwapFree:"), memval("PageTables:"), memval("Committed_AS:"), memval("AnonPages:")); }
		usleep(50000);
	}
	for (int i = 0; i < nw; i++) { char x[64]; snprintf(x, 64, "/cg/w%d/cgroup.kill", i); put(x, "1"); } sleep(3); while (waitpid(-1, 0, WNOHANG) > 0); put("/sys/kernel/mm/ksm/run", "2"); put("/proc/sys/vm/drop_caches", "3"); sleep(2);
	say("END runs %llu avail %ld slab-unrecl %ld swapfree %ld/%ld pt %ld commit %ld anon %ld shmem %ld", (unsigned long long)runs, memval("MemAvailable:"), memval("SUnreclaim:"), memval("SwapFree:"), memval("SwapTotal:"), memval("PageTables:"), memval("Committed_AS:"), memval("AnonPages:"), memval("Shmem:"));
	if (!access("/sys/kernel/debug/kmemleak", R_OK)) { put("/sys/kernel/debug/kmemleak", "scan"); sleep(6); put("/sys/kernel/debug/kmemleak", "scan"); char b[4096]; int f = open("/sys/kernel/debug/kmemleak", O_RDONLY); long n, t = 0; while (f >= 0 && (n = read(f, b, 4096)) > 0 && (t += n) < 60000) write(1, b, n); }
	say("FUZZ-COMPLETE"); sync(); reboot(RB_POWER_OFF); return 0;
}
