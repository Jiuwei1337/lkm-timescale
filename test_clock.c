#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <linux/futex.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/epoll.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef int (*vdso_clock_gettime_fn)(clockid_t, struct timespec *);
typedef int (*vdso_gettimeofday_fn)(struct timeval *, void *);

static vdso_clock_gettime_fn g_vdso_cgt;
static vdso_gettimeofday_fn g_vdso_gtod;

static void init_vdso_syms(void)
{
	uintptr_t ehdr_addr = (uintptr_t)getauxval(AT_SYSINFO_EHDR);
	const Elf64_Ehdr *ehdr;
	const Elf64_Phdr *phdr;
	const Elf64_Dyn *dyn = NULL;
	uintptr_t slide = 0;
	const char *strtab = NULL;
	const Elf64_Sym *symtab = NULL;
	const uint32_t *hashtab = NULL;

	if (!ehdr_addr)
		return;
	ehdr = (const Elf64_Ehdr *)ehdr_addr;
	phdr = (const Elf64_Phdr *)(ehdr_addr + ehdr->e_phoff);

	for (int i = 0; i < ehdr->e_phnum; i++) {
		if (phdr[i].p_type == PT_LOAD && slide == 0)
			slide = ehdr_addr - phdr[i].p_vaddr;
		if (phdr[i].p_type == PT_DYNAMIC)
			dyn = (const Elf64_Dyn *)(ehdr_addr + phdr[i].p_offset);
	}
	if (!dyn)
		return;

	for (const Elf64_Dyn *d = dyn; d->d_tag != DT_NULL; d++) {
		if (d->d_tag == DT_STRTAB)
			strtab = (const char *)(slide + d->d_un.d_ptr);
		else if (d->d_tag == DT_SYMTAB)
			symtab = (const Elf64_Sym *)(slide + d->d_un.d_ptr);
		else if (d->d_tag == DT_HASH)
			hashtab = (const uint32_t *)(slide + d->d_un.d_ptr);
	}
	if (!strtab || !symtab || !hashtab)
		return;

	uint32_t nchain = hashtab[1];
	for (uint32_t i = 0; i < nchain; i++) {
		const char *name = strtab + symtab[i].st_name;
		if (!strcmp(name, "__kernel_clock_gettime"))
			g_vdso_cgt = (vdso_clock_gettime_fn)(slide + symtab[i].st_value);
		else if (!strcmp(name, "__kernel_gettimeofday"))
			g_vdso_gtod = (vdso_gettimeofday_fn)(slide + symtab[i].st_value);
	}
}

static int sys_clock_gettime(clockid_t clk, struct timespec *ts)
{
	return syscall(SYS_clock_gettime, clk, ts);
}

static inline uint64_t read_cntvct(void)
{
	uint64_t val;
	asm volatile("isb; mrs %0, cntvct_el0" : "=r"(val) :: "memory");
	return val;
}

static inline uint64_t read_cntfrq(void)
{
	uint64_t val;
	asm volatile("mrs %0, cntfrq_el0" : "=r"(val));
	return val;
}

static long long ts_to_ns(const struct timespec *ts)
{
	return (long long)ts->tv_sec * 1000000000LL + ts->tv_nsec;
}

static double wall_ms_diff(const struct timespec *a, const struct timespec *b)
{
	return (double)(ts_to_ns(b) - ts_to_ns(a)) / 1e6;
}

static double tv_ms_diff(const struct timeval *a, const struct timeval *b)
{
	long long ua = (long long)a->tv_sec * 1000000LL + a->tv_usec;
	long long ub = (long long)b->tv_sec * 1000000LL + b->tv_usec;
	return (double)(ub - ua) / 1000.0;
}

static int run_timed_window(uid_t uid, const char *mode)
{
	int p_ready[2], p_go[2];
	if (pipe(p_ready) != 0 || pipe(p_go) != 0) {
		perror("pipe");
		return 1;
	}

	pid_t pid = fork();
	if (pid == 0) {
		close(p_ready[0]);
		close(p_go[1]);

		if (uid != 0) {
			if (setgid(uid) != 0 || setuid(uid) != 0)
				_exit(2);
			usleep(5000);
		}
		init_vdso_syms();

		if (!strcmp(mode, "vdso_mono")) {
			struct timespec t0, t1;
			char ch = 'R';
			if (!g_vdso_cgt) _exit(4);
			g_vdso_cgt(CLOCK_MONOTONIC, &t0);
			if (write(p_ready[1], &ch, 1) != 1) _exit(5);
			if (read(p_go[0], &ch, 1) != 1) _exit(6);
			g_vdso_cgt(CLOCK_MONOTONIC, &t1);
			printf("vdso_mono_ms=%.2f ", wall_ms_diff(&t0, &t1));
			fflush(stdout);
			_exit(0);
		} else if (!strcmp(mode, "vdso_gtod")) {
			struct timeval tv0, tv1;
			char ch = 'R';
			if (!g_vdso_gtod) _exit(4);
			g_vdso_gtod(&tv0, NULL);
			if (write(p_ready[1], &ch, 1) != 1) _exit(5);
			if (read(p_go[0], &ch, 1) != 1) _exit(6);
			g_vdso_gtod(&tv1, NULL);
			printf("vdso_gtod_ms=%.2f ", tv_ms_diff(&tv0, &tv1));
			fflush(stdout);
			_exit(0);
		} else if (!strcmp(mode, "raw_cntvct")) {
			uint64_t frq = read_cntfrq();
			uint64_t c0, c1;
			char ch = 'R';
			c0 = read_cntvct();
			if (write(p_ready[1], &ch, 1) != 1) _exit(5);
			if (read(p_go[0], &ch, 1) != 1) _exit(6);
			c1 = read_cntvct();
			double ms = (double)(c1 - c0) * 1000.0 / (double)frq;
			printf("cntvct_ms=%.2f ", ms);
			fflush(stdout);
			_exit(0);
		} else if (!strcmp(mode, "freeze_test")) {
			uint64_t frq = read_cntfrq();
			struct timespec t0, t1, s0, s1, req = {0, 200000000};
			uint64_t c0, c1;
			char ch = 'R';
			if (!g_vdso_cgt) _exit(4);
			g_vdso_cgt(CLOCK_MONOTONIC, &t0);
			c0 = read_cntvct();
			if (write(p_ready[1], &ch, 1) != 1) _exit(5);
			if (read(p_go[0], &ch, 1) != 1) _exit(6);
			g_vdso_cgt(CLOCK_MONOTONIC, &t1);
			c1 = read_cntvct();
			/* Verify sleep still runs alive (not deadlocked) while frozen */
			sys_clock_gettime(CLOCK_MONOTONIC, &s0);
			syscall(SYS_nanosleep, &req, NULL);
			sys_clock_gettime(CLOCK_MONOTONIC, &s1);
			printf("freeze_vdso_ms=%.2f freeze_cntvct_ms=%.2f sleep_alive_delta_ms=%.2f ",
			       wall_ms_diff(&t0, &t1),
			       (double)(c1 - c0) * 1000.0 / (double)frq,
			       wall_ms_diff(&s0, &s1));
			fflush(stdout);
			_exit(0);
		} else if (!strcmp(mode, "jump_test")) {
			uint64_t frq = read_cntfrq();
			struct timespec t0, t1;
			struct timeval tv0, tv1;
			uint64_t c0, c1;
			char ch = 'R';
			if (!g_vdso_cgt || !g_vdso_gtod) _exit(4);
			g_vdso_cgt(CLOCK_MONOTONIC, &t0);
			g_vdso_gtod(&tv0, NULL);
			c0 = read_cntvct();
			if (write(p_ready[1], &ch, 1) != 1) _exit(5);
			if (read(p_go[0], &ch, 1) != 1) _exit(6);
			g_vdso_cgt(CLOCK_MONOTONIC, &t1);
			g_vdso_gtod(&tv1, NULL);
			c1 = read_cntvct();
			printf("jump_vdso_mono_ms=%.2f jump_vdso_gtod_ms=%.2f jump_cntvct_ms=%.2f ",
			       wall_ms_diff(&t0, &t1),
			       tv_ms_diff(&tv0, &tv1),
			       (double)(c1 - c0) * 1000.0 / (double)frq);
			fflush(stdout);
			_exit(0);
		}
		_exit(3);
	}

	close(p_ready[1]);
	close(p_go[0]);

	char ch = 0;
	struct timespec p0, p1, req = {0, 500000000};
	if (read(p_ready[0], &ch, 1) != 1) {
		close(p_ready[0]);
		close(p_go[1]);
		waitpid(pid, NULL, 0);
		return 1;
	}
	sys_clock_gettime(CLOCK_MONOTONIC, &p0);
	if (!strcmp(mode, "jump_test")) {
		FILE *fp = fopen("/proc/uid_speed", "w");
		if (fp) {
			fputs("jump 60000\n", fp);
			fclose(fp);
		}
		struct timespec short_req = {0, 50000000};
		syscall(SYS_nanosleep, &short_req, NULL);
	} else {
		syscall(SYS_nanosleep, &req, NULL);
	}
	sys_clock_gettime(CLOCK_MONOTONIC, &p1);
	if (write(p_go[1], "G", 1) != 1) {
		perror("write p_go");
	}
	close(p_ready[0]);
	close(p_go[1]);

	int status = 0;
	waitpid(pid, &status, 0);
	printf("wall_ms=%.2f (uid=%u mode=%s)\n", wall_ms_diff(&p0, &p1),
	       (unsigned)uid, mode);
	return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

static int run_single(uid_t uid, const char *mode)
{
	if (!strcmp(mode, "vdso_mono") || !strcmp(mode, "vdso_gtod") ||
	    !strcmp(mode, "raw_cntvct") || !strcmp(mode, "freeze_test") ||
	    !strcmp(mode, "jump_test"))
		return run_timed_window(uid, mode);

	struct timespec p0, p1;
	sys_clock_gettime(CLOCK_MONOTONIC, &p0);

	pid_t pid = fork();
	if (pid == 0) {
		if (uid != 0) {
			if (setgid(uid) != 0 || setuid(uid) != 0)
				_exit(2);
			usleep(5000);
		}
		init_vdso_syms();

		if (!strcmp(mode, "nanosleep")) {
			struct timespec t0, t1, req = {0, 400000000};
			sys_clock_gettime(CLOCK_MONOTONIC, &t0);
			syscall(SYS_nanosleep, &req, NULL);
			sys_clock_gettime(CLOCK_MONOTONIC, &t1);
			printf("perceived_ms=%.2f ", wall_ms_diff(&t0, &t1));
			fflush(stdout);
			_exit(0);
		} else if (!strcmp(mode, "clock_nanosleep")) {
			struct timespec t0, t1, req = {0, 400000000};
			sys_clock_gettime(CLOCK_MONOTONIC, &t0);
			syscall(SYS_clock_nanosleep, CLOCK_MONOTONIC, 0, &req, NULL);
			sys_clock_gettime(CLOCK_MONOTONIC, &t1);
			printf("perceived_ms=%.2f ", wall_ms_diff(&t0, &t1));
			fflush(stdout);
			_exit(0);
		} else if (!strcmp(mode, "epoll")) {
			struct timespec t0, t1;
			int ep = epoll_create1(0);
			struct epoll_event ev;
			sys_clock_gettime(CLOCK_MONOTONIC, &t0);
			syscall(SYS_epoll_pwait, ep, &ev, 1, 400, NULL, 8);
			sys_clock_gettime(CLOCK_MONOTONIC, &t1);
			close(ep);
			printf("perceived_ms=%.2f ", wall_ms_diff(&t0, &t1));
			fflush(stdout);
			_exit(0);
		} else if (!strcmp(mode, "futex")) {
			struct timespec t0, t1, fto = {0, 400000000};
			uint32_t fut = 0;
			sys_clock_gettime(CLOCK_MONOTONIC, &t0);
			syscall(SYS_futex, &fut, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 0, &fto, NULL, 0);
			sys_clock_gettime(CLOCK_MONOTONIC, &t1);
			printf("perceived_ms=%.2f ", wall_ms_diff(&t0, &t1));
			fflush(stdout);
			_exit(0);
		} else if (!strcmp(mode, "ppoll")) {
			struct timespec t0, t1, pto = {0, 400000000};
			sys_clock_gettime(CLOCK_MONOTONIC, &t0);
			syscall(SYS_ppoll, NULL, 0, &pto, NULL, 8);
			sys_clock_gettime(CLOCK_MONOTONIC, &t1);
			printf("perceived_ms=%.2f ", wall_ms_diff(&t0, &t1));
			fflush(stdout);
			_exit(0);
		} else if (!strcmp(mode, "timerfd")) {
			struct timespec t0, t1;
			int tfd = timerfd_create(CLOCK_MONOTONIC, 0);
			struct itimerspec its = {{0, 0}, {0, 400000000}};
			uint64_t exp = 0;
			sys_clock_gettime(CLOCK_MONOTONIC, &t0);
			syscall(SYS_timerfd_settime, tfd, 0, &its, NULL);
			if (read(tfd, &exp, sizeof(exp)) < 0)
				perror("read timerfd");
			sys_clock_gettime(CLOCK_MONOTONIC, &t1);
			close(tfd);
			printf("perceived_ms=%.2f ", wall_ms_diff(&t0, &t1));
			fflush(stdout);
			_exit(0);
		} else if (!strcmp(mode, "vdso_stress")) {
			struct timespec prev_ts, cur_ts;
			uint64_t prev_vct, cur_vct;
			long long vdso_back = 0, vct_back = 0;
			const int samples = 25000;
			if (!g_vdso_cgt) _exit(4);
			g_vdso_cgt(CLOCK_MONOTONIC, &prev_ts);
			prev_vct = read_cntvct();
			for (int i = 0; i < samples; i++) {
				g_vdso_cgt(CLOCK_MONOTONIC, &cur_ts);
				cur_vct = read_cntvct();
				if (ts_to_ns(&cur_ts) < ts_to_ns(&prev_ts))
					vdso_back++;
				if (cur_vct < prev_vct)
					vct_back++;
				prev_ts = cur_ts;
				prev_vct = cur_vct;
				usleep(80);
			}
			printf("vdso_stress: samples=%d vdso_backward=%lld cntvct_backward=%lld ",
			       samples, vdso_back, vct_back);
			fflush(stdout);
			_exit(0);
		}
		_exit(3);
	}

	int status = 0;
	waitpid(pid, &status, 0);
	sys_clock_gettime(CLOCK_MONOTONIC, &p1);
	printf("wall_ms=%.2f (uid=%u mode=%s)\n", wall_ms_diff(&p0, &p1), (unsigned)uid, mode);
	return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

int main(int argc, char **argv)
{
	if (argc < 3) {
		fprintf(stderr,
			"Usage: %s <uid> <nanosleep|clock_nanosleep|epoll|futex|ppoll|timerfd|vdso_mono|vdso_gtod|raw_cntvct|vdso_stress|freeze_test|jump_test>\n",
			argv[0]);
		return 1;
	}
	uid_t uid = (uid_t)atoi(argv[1]);
	return run_single(uid, argv[2]);
}
