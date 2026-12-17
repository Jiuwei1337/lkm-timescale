// SPDX-License-Identifier: GPL-2.0
/*
 * uid_speed.c - Stage 3 Per-UID Full Time, Sleep & Hardware Counter Virtualization (GKI 5.10)
 *
 * Stage 2:
 *   - Syscall read-time kretprobes: clock_gettime / clock_gettime32 / gettimeofday / compat_gettimeofday
 *   - Sleep/wait kprobes: do_nanosleep / do_futex / do_epoll_wait / do_sys_poll / do_timerfd_settime
 * Stage 3:
 *   - Per-CPU CNTKCTL_EL1.EL0VCTEN gating via exported GKI vendor hook android_vh_is_fpsimd_save
 *   - Trapped CNTVCT_EL0 kretprobes on cntvct_read_handler / compat_cntvct_read_handler:
 *       * Path A ([vdso] 64-bit / 32-bit Thumb-2): redirect PC to fallback (svc #0)
 *       * Path B (app/engine raw mrs cntvct_el0 or mrrc): monotonic DOM_CNTVCT tick scaling
 */

#include <asm/esr.h>
#include <asm/sysreg.h>
#include <clocksource/arm_arch_timer.h>
#include <linux/atomic.h>
#include <linux/cred.h>
#include <linux/futex.h>
#include <linux/hrtimer.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/limits.h>
#include <linux/math64.h>
#include <linux/mm_types.h>
#include <linux/module.h>
#include <linux/percpu.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/time32.h>
#include <linux/time64.h>
#include <linux/timekeeping.h>
#include <linux/timerfd.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>
#include <trace/hooks/fpsimd.h>
#include <uapi/linux/time.h>

#define PROC_NAME "uid_speed"
#define SCALE_MIN 100U     /* 0.1x */
#define SCALE_MAX 100000U  /* 100.0x */
#define SCALE_ONE 1000U    /* 1.0x */
#define MIN_SLEEP_NS 1000LL

enum clock_domain {
	DOM_MONO   = 0,
	DOM_BOOT   = 1,
	DOM_RAW    = 2,
	DOM_REAL   = 3,
	DOM_CNTVCT = 4,
	DOM_COUNT  = 5,
};

struct domain_state {
	bool inited;
	s64 base_real_ns;
	s64 base_fake_ns;
	s64 last_fake_ns;
};

struct uid_speed_state {
	bool enabled;
	bool soft_off;
	bool scale_realtime;
	bool trap_cntvct;
	bool scale_sleep;
	u32 target_uid;
	u32 scale_milli;
	s64 total_jump_ms;
	struct domain_state dom[DOM_COUNT];
};

static DEFINE_RAW_SPINLOCK(state_lock);
static DEFINE_PER_CPU(bool, cpu_vct_trapped);

static struct uid_speed_state g_state = {
	.enabled = false,
	.soft_off = false,
	.scale_realtime = false,
	.trap_cntvct = true,
	.scale_sleep = true,
	.target_uid = 0,
	.scale_milli = SCALE_ONE,
	.total_jump_ms = 0,
};

static atomic64_t g_hits_gettime  = ATOMIC64_INIT(0);
static atomic64_t g_hits_sleep    = ATOMIC64_INIT(0);
static atomic64_t g_hits_vdso     = ATOMIC64_INIT(0);
static atomic64_t g_hits_cntvct   = ATOMIC64_INIT(0);
static atomic64_t g_hits_sys_skip = ATOMIC64_INIT(0);
static struct proc_dir_entry *g_proc_entry;
static bool g_vh_ok;

struct cg_ctx {
	clockid_t clk;
	void __user *ptr;
	bool active;
};

struct vct_ctx {
	u32 esr;
	struct pt_regs *uregs;
	bool active;
};

static inline bool is_excluded_runtime_thread(const char *comm)
{
	switch (comm[0]) {
	case 'S':
		return !strncmp(comm, "SoundDecoder", 12) ||
		       !strncmp(comm, "SoundPool", 9) ||
		       !strncmp(comm, "SurfaceSync", 11);
	case 'N':
		return !strncmp(comm, "NDK MediaCodec", 14);
	case 'M':
		return !strncmp(comm, "MediaCodec", 10);
	case 'C':
		return !strncmp(comm, "CCodec", 6) ||
		       !strncmp(comm, "CodecLooper", 11);
	case 'A':
		return !strncmp(comm, "AudioTrack", 10) ||
		       !strncmp(comm, "AudioOut", 8) ||
		       !strncmp(comm, "AudioPort", 9);
	case 'R':
		return !strncmp(comm, "RenderThread", 12) ||
		       !strncmp(comm, "ReferenceQueueD", 15);
	case 'h':
		return !strncmp(comm, "hwuiTask", 8);
	case 'b':
		return !strncmp(comm, "binder:", 7);
	case 'H':
		return !strncmp(comm, "HwBinder:", 9) ||
		       !strncmp(comm, "HeapTaskDaemon", 14);
	case 'F':
		return !strncmp(comm, "FinalizerWatchd", 15);
	case 'J':
		return !strncmp(comm, "Jit thread pool", 15);
	case 'P':
		return !strncmp(comm, "Profile Saver", 13);
	default:
		return false;
	}
}

static inline bool uid_match_fast(void)
{
	if (!READ_ONCE(g_state.enabled))
		return false;
	if (from_kuid(&init_user_ns, current_uid()) !=
	    READ_ONCE(g_state.target_uid))
		return false;
	if (unlikely(is_excluded_runtime_thread(current->comm))) {
		atomic64_inc(&g_hits_sys_skip);
		return false;
	}
	return true;
}

static inline bool task_matches_target_uid(struct task_struct *tsk)
{
	u32 uid;

	if (!tsk || (tsk->flags & PF_KTHREAD))
		return false;
	if (unlikely(is_excluded_runtime_thread(tsk->comm)))
		return false;
	rcu_read_lock();
	uid = from_kuid(&init_user_ns, task_uid(tsk));
	rcu_read_unlock();
	return uid == READ_ONCE(g_state.target_uid);
}

static s64 read_real_ns(enum clock_domain dom)
{
	struct timespec64 ts;

	switch (dom) {
	case DOM_MONO:
		ktime_get_ts64(&ts);
		return timespec64_to_ns(&ts);
	case DOM_BOOT:
		return ktime_to_ns(ktime_get_with_offset(TK_OFFS_BOOT));
	case DOM_RAW:
		ktime_get_raw_ts64(&ts);
		return timespec64_to_ns(&ts);
	case DOM_REAL:
		ktime_get_real_ts64(&ts);
		return timespec64_to_ns(&ts);
	case DOM_CNTVCT:
		return (s64)read_sysreg(cntvct_el0);
	default:
		ktime_get_ts64(&ts);
		return timespec64_to_ns(&ts);
	}
}

static int clockid_to_domain(clockid_t clk, bool scale_rt)
{
	switch (clk) {
	case CLOCK_MONOTONIC:
	case CLOCK_MONOTONIC_COARSE:
		return DOM_MONO;
	case CLOCK_BOOTTIME:
	case CLOCK_BOOTTIME_ALARM:
		return DOM_BOOT;
	case CLOCK_MONOTONIC_RAW:
		return DOM_RAW;
	case CLOCK_REALTIME:
	case CLOCK_REALTIME_COARSE:
	case CLOCK_REALTIME_ALARM:
		return scale_rt ? DOM_REAL : -1;
	default:
		return -1;
	}
}

static inline s64 mul_s64_u32_div(s64 val, u32 mul, u32 divisor)
{
	if (val < 0)
		return -(s64)mul_u64_u32_div((u64)(-val), mul, divisor);
	return (s64)mul_u64_u32_div((u64)val, mul, divisor);
}

static s64 real_to_fake_locked(enum clock_domain dom, s64 real_ns)
{
	struct domain_state *d = &g_state.dom[dom];
	s64 delta, fake;

	if (!d->inited) {
		d->base_real_ns = real_ns;
		d->base_fake_ns = real_ns;
		d->last_fake_ns = real_ns;
		d->inited = true;
		return real_ns;
	}

	if (g_state.scale_milli == 0)
		return d->base_fake_ns;

	delta = real_ns - d->base_real_ns;
	fake = d->base_fake_ns +
	       mul_s64_u32_div(delta, g_state.scale_milli, SCALE_ONE);

	if (dom != DOM_REAL && fake < d->last_fake_ns)
		fake = d->last_fake_ns;
	d->last_fake_ns = fake;
	return fake;
}

static s64 transform_read_ns(enum clock_domain dom, s64 real_ns)
{
	unsigned long flags;
	s64 fake;

	raw_spin_lock_irqsave(&state_lock, flags);
	if (!g_state.enabled) {
		raw_spin_unlock_irqrestore(&state_lock, flags);
		return real_ns;
	}
	fake = real_to_fake_locked(dom, real_ns);
	raw_spin_unlock_irqrestore(&state_lock, flags);
	return fake;
}

static bool fake_to_real_ns(enum clock_domain dom, s64 fake_ns, s64 *out_real)
{
	unsigned long flags;
	struct domain_state *d;
	s64 fdelta, real, cur_real;
	u32 sc;

	raw_spin_lock_irqsave(&state_lock, flags);
	if (!g_state.enabled) {
		raw_spin_unlock_irqrestore(&state_lock, flags);
		return false;
	}
	d = &g_state.dom[dom];
	if (!d->inited) {
		raw_spin_unlock_irqrestore(&state_lock, flags);
		return false;
	}
	sc = g_state.scale_milli;
	fdelta = fake_ns - d->base_fake_ns;
	if (sc == 0) {
		cur_real = read_real_ns(dom);
		real = (fdelta > 0) ? (cur_real + fdelta) : cur_real;
	} else {
		real = d->base_real_ns +
		       mul_s64_u32_div(fdelta, SCALE_ONE, sc);
	}
	raw_spin_unlock_irqrestore(&state_lock, flags);

	*out_real = real;
	return true;
}

static inline s64 scale_rel_ns(s64 rel_ns, u32 scale_milli)
{
	s64 scaled;

	if (rel_ns <= 0 || scale_milli == 0 || scale_milli == SCALE_ONE)
		return rel_ns;
	scaled = mul_s64_u32_div(rel_ns, SCALE_ONE, scale_milli);
	if (scaled < MIN_SLEEP_NS)
		scaled = MIN_SLEEP_NS;
	return scaled;
}

static void reanchor_all_domains_locked(void)
{
	int i;

	for (i = 0; i < DOM_COUNT; i++) {
		struct domain_state *d = &g_state.dom[i];
		s64 cur_real, cur_fake;

		if (!d->inited)
			continue;
		cur_real = read_real_ns((enum clock_domain)i);
		cur_fake = real_to_fake_locked((enum clock_domain)i, cur_real);
		d->base_real_ns = cur_real;
		d->base_fake_ns = cur_fake;
	}
}

static void apply_time_jump_locked(s64 delta_ms)
{
	int i;
	s64 delta_ns, delta_ticks;
	u64 frq;

	if (delta_ms > 31536000000LL)
		delta_ms = 31536000000LL;
	else if (delta_ms < -31536000000LL)
		delta_ms = -31536000000LL;

	for (i = 0; i < DOM_COUNT; i++) {
		struct domain_state *d = &g_state.dom[i];

		if (!d->inited) {
			s64 now = read_real_ns((enum clock_domain)i);

			d->base_real_ns = now;
			d->base_fake_ns = now;
			d->last_fake_ns = now;
			d->inited = true;
		}
	}

	reanchor_all_domains_locked();

	delta_ns = delta_ms * NSEC_PER_MSEC;
	for (i = 0; i < DOM_CNTVCT; i++) {
		struct domain_state *d = &g_state.dom[i];

		d->base_fake_ns += delta_ns;
		if (delta_ns < 0 || d->base_fake_ns > d->last_fake_ns)
			d->last_fake_ns = d->base_fake_ns;
	}

	frq = read_sysreg(cntfrq_el0);
	delta_ticks = mul_s64_u32_div(delta_ns, (u32)frq, (u32)NSEC_PER_SEC);
	g_state.dom[DOM_CNTVCT].base_fake_ns += delta_ticks;
	if (delta_ticks < 0 ||
	    g_state.dom[DOM_CNTVCT].base_fake_ns >
		    g_state.dom[DOM_CNTVCT].last_fake_ns)
		g_state.dom[DOM_CNTVCT].last_fake_ns =
			g_state.dom[DOM_CNTVCT].base_fake_ns;

	g_state.total_jump_ms += delta_ms;
}

static s64 max_forward_offset_ns_locked(void)
{
	int i;
	s64 max_off = 0;

	for (i = 0; i < DOM_CNTVCT; i++) {
		struct domain_state *d = &g_state.dom[i];
		s64 cur_real, cur_fake, off;

		if (i == DOM_REAL && !g_state.scale_realtime)
			continue;
		if (!d->inited)
			continue;
		cur_real = read_real_ns((enum clock_domain)i);
		cur_fake = real_to_fake_locked((enum clock_domain)i, cur_real);
		off = cur_fake - cur_real;
		if (off > max_off)
			max_off = off;
	}
	return max_off;
}

static void reset_domains_locked(void)
{
	memset(g_state.dom, 0, sizeof(g_state.dom));
}

/* ---------- Per-CPU CNTKCTL_EL1 vendor hook & IPI sync ---------- */

static void vh_is_fpsimd_save(void *data, struct task_struct *prev,
			      struct task_struct *next)
{
	bool want_trap = READ_ONCE(g_state.enabled) &&
			 READ_ONCE(g_state.trap_cntvct) &&
			 task_matches_target_uid(next);
	bool is_trapped = __this_cpu_read(cpu_vct_trapped);

	if (want_trap) {
		/* Always clear: erratum_1418040_thread_switch sets EL0VCTEN=1 above us */
		sysreg_clear_set(cntkctl_el1, ARCH_TIMER_USR_VCT_ACCESS_EN, 0);
		__this_cpu_write(cpu_vct_trapped, true);
	} else if (is_trapped) {
		if (!is_compat_thread(task_thread_info(next)))
			sysreg_clear_set(cntkctl_el1, 0, ARCH_TIMER_USR_VCT_ACCESS_EN);
		__this_cpu_write(cpu_vct_trapped, false);
	}
}

static void sync_cntkctl_cpu(void *info)
{
	bool want_trap = READ_ONCE(g_state.enabled) &&
			 READ_ONCE(g_state.trap_cntvct) &&
			 task_matches_target_uid(current);

	if (want_trap)
		sysreg_clear_set(cntkctl_el1, ARCH_TIMER_USR_VCT_ACCESS_EN, 0);
	else if (!is_compat_thread(task_thread_info(current)))
		sysreg_clear_set(cntkctl_el1, 0, ARCH_TIMER_USR_VCT_ACCESS_EN);
	isb();
	__this_cpu_write(cpu_vct_trapped, want_trap);
}

static void restore_cntkctl_cpu(void *info)
{
	if (!is_compat_thread(task_thread_info(current)))
		sysreg_clear_set(cntkctl_el1, 0, ARCH_TIMER_USR_VCT_ACCESS_EN);
	isb();
	__this_cpu_write(cpu_vct_trapped, false);
}

/* ---------- Trapped CNTVCT_EL0 / CP15 kretprobes ---------- */

static int vct_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct vct_ctx *ctx = (struct vct_ctx *)ri->data;
	struct pt_regs *uregs;

	ctx->active = false;
	if (!uid_match_fast() || !READ_ONCE(g_state.trap_cntvct))
		return 1;

	uregs = (struct pt_regs *)regs->regs[1];
	if (!uregs || !user_mode(uregs))
		return 1;

	ctx->esr = (u32)regs->regs[0];
	ctx->uregs = uregs;
	ctx->active = true;
	return 0;
}

static int vct64_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct vct_ctx *ctx = (struct vct_ctx *)ri->data;
	struct pt_regs *uregs;
	struct mm_struct *mm;
	unsigned long vdso_base, pc_trap;
	int rt;

	if (!ctx->active || !uid_match_fast() || !READ_ONCE(g_state.trap_cntvct))
		return 0;

	uregs = ctx->uregs;
	pc_trap = (unsigned long)uregs->pc - 4;
	mm = current->mm;
	vdso_base = mm ? (unsigned long)mm->context.vdso : 0;

	/* Path A: [vdso] -> redirect back to cbz fallback (svc #0) */
	if (vdso_base && pc_trap >= vdso_base + 8 &&
	    pc_trap < vdso_base + 2 * PAGE_SIZE) {
		u32 insns[2];
		unsigned long rem;

		pagefault_disable();
		rem = __copy_from_user_inatomic(
			insns, (const void __user *)(pc_trap - 8), sizeof(insns));
		pagefault_enable();

		if (!rem && (insns[0] & 0xff000000U) == 0x34000000U &&
		    insns[1] == 0xd5033fdfU) {
			s32 imm19 = ((s32)((insns[0] >> 5) & 0x7ffffU) << 13) >> 13;
			unsigned long fallback_pc =
				(pc_trap - 8) + (unsigned long)((s64)imm19 << 2);

			if (fallback_pc >= vdso_base &&
			    fallback_pc < vdso_base + 2 * PAGE_SIZE) {
				uregs->pc = fallback_pc;
				atomic64_inc(&g_hits_vdso);
				return 0;
			}
		}
	}

	/* Path B: raw user mrs xN, cntvct_el0 outside [vdso] */
	rt = ESR_ELx_SYS64_ISS_RT(ctx->esr);
	if (rt < 31) {
		s64 real_ticks = (s64)uregs->regs[rt];
		s64 fake_ticks = transform_read_ns(DOM_CNTVCT, real_ticks);

		uregs->regs[rt] = (u64)fake_ticks;
		atomic64_inc(&g_hits_cntvct);
	}
	return 0;
}

static inline s32 decode_t32_bne_imm(u16 hw0, u16 hw1)
{
	u32 s = (hw0 >> 10) & 1U;
	u32 j1 = (hw1 >> 13) & 1U;
	u32 j2 = (hw1 >> 11) & 1U;
	u32 imm6 = hw0 & 0x3fU;
	u32 imm11 = hw1 & 0x7ffU;
	u32 u = (s << 20) | (j2 << 19) | (j1 << 18) | (imm6 << 12) | (imm11 << 1);

	return ((s32)(u << 11)) >> 11;
}

static int vct32_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct vct_ctx *ctx = (struct vct_ctx *)ri->data;
	struct pt_regs *uregs;
	struct mm_struct *mm;
	unsigned long vdso_base, pc_trap, fallback_pc = 0;
	int rt, rt2;
	u64 real_ticks, fake_ticks;

	if (!ctx->active || !uid_match_fast() || !READ_ONCE(g_state.trap_cntvct))
		return 0;

	uregs = ctx->uregs;
	pc_trap = (unsigned long)uregs->pc - 4;
	mm = current->mm;
	vdso_base = mm ? (unsigned long)mm->context.vdso : 0;

	/* Path A: 32-bit Thumb-2 [vdso] -> redirect back to syscall fallback */
	if (vdso_base && (uregs->pstate & PSR_AA32_T_BIT) &&
	    pc_trap >= vdso_base + 10 && pc_trap < vdso_base + 2 * PAGE_SIZE) {
		u16 h[5];
		unsigned long rem;

		pagefault_disable();
		rem = __copy_from_user_inatomic(
			h, (const void __user *)(pc_trap - 10), sizeof(h));
		pagefault_enable();

		if (!rem) {
			if (h[3] == 0xf3bfU && h[4] == 0x8f6fU) {
				if ((h[2] & 0xff00U) == 0xd100U) {
					fallback_pc = (pc_trap - 6) + 4 +
						      ((s32)(s8)(h[2] & 0xffU) << 1);
				} else if ((h[1] & 0xfbc0U) == 0xf040U &&
					   (h[2] & 0xd000U) == 0x8000U) {
					fallback_pc = (pc_trap - 8) + 4 +
						      decode_t32_bne_imm(h[1], h[2]);
				}
			} else if (h[2] == 0xf3bfU && h[3] == 0x8f6fU) {
				if ((h[0] & 0xfbc0U) == 0xf040U &&
				    (h[1] & 0xd000U) == 0x8000U) {
					fallback_pc = (pc_trap - 10) + 4 +
						      decode_t32_bne_imm(h[0], h[1]);
				}
			}
		}

		if (fallback_pc >= vdso_base &&
		    fallback_pc < vdso_base + 2 * PAGE_SIZE &&
		    !(fallback_pc & 1UL)) {
			uregs->pc = fallback_pc;
			atomic64_inc(&g_hits_vdso);
			return 0;
		}
	}

	/* Path B: raw user mrrc p15, 1 outside [vdso] */
	rt = (ctx->esr & ESR_ELx_CP15_64_ISS_RT_MASK) >>
	     ESR_ELx_CP15_64_ISS_RT_SHIFT;
	rt2 = (ctx->esr & ESR_ELx_CP15_64_ISS_RT2_MASK) >>
	      ESR_ELx_CP15_64_ISS_RT2_SHIFT;

	real_ticks = ((u64)(u32)(rt2 < 31 ? uregs->regs[rt2] : 0) << 32) |
		     (u32)(rt < 31 ? uregs->regs[rt] : 0);
	fake_ticks = (u64)transform_read_ns(DOM_CNTVCT, (s64)real_ticks);

	if (rt < 31)
		uregs->regs[rt] = lower_32_bits(fake_ticks);
	if (rt2 < 31)
		uregs->regs[rt2] = upper_32_bits(fake_ticks);
	atomic64_inc(&g_hits_cntvct);
	return 0;
}

/* ---------- Read-time syscall kretprobes ---------- */

static int cg64_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct pt_regs *uregs;
	struct cg_ctx *ctx = (struct cg_ctx *)ri->data;
	clockid_t clk;
	void __user *tp;

	ctx->active = false;
	if (!uid_match_fast())
		return 1;

	uregs = (struct pt_regs *)regs->regs[0];
	if (!uregs)
		return 1;

	clk = (clockid_t)(s32)uregs->regs[0];
	tp = is_compat_task() ? (void __user *)(unsigned long)(u32)uregs->regs[1]
			      : (void __user *)uregs->regs[1];
	if (!tp || clockid_to_domain(clk, READ_ONCE(g_state.scale_realtime)) < 0)
		return 1;

	ctx->clk = clk;
	ctx->ptr = tp;
	ctx->active = true;
	return 0;
}

static int cg64_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct cg_ctx *ctx = (struct cg_ctx *)ri->data;
	struct __kernel_timespec kts;
	struct timespec64 ts64;
	s64 real_ns, fake_ns;
	int dom;
	unsigned long rem;

	if (!ctx->active || regs_return_value(regs) != 0)
		return 0;

	dom = clockid_to_domain(ctx->clk, READ_ONCE(g_state.scale_realtime));
	if (dom < 0)
		return 0;

	pagefault_disable();
	rem = __copy_from_user_inatomic(&kts, ctx->ptr, sizeof(kts));
	pagefault_enable();
	if (rem)
		return 0;

	ts64.tv_sec = kts.tv_sec;
	ts64.tv_nsec = kts.tv_nsec;
	real_ns = timespec64_to_ns(&ts64);
	fake_ns = transform_read_ns((enum clock_domain)dom, real_ns);
	ts64 = ns_to_timespec64(fake_ns);
	kts.tv_sec = ts64.tv_sec;
	kts.tv_nsec = ts64.tv_nsec;

	pagefault_disable();
	rem = __copy_to_user_inatomic(ctx->ptr, &kts, sizeof(kts));
	pagefault_enable();
	if (!rem)
		atomic64_inc(&g_hits_gettime);
	return 0;
}

static int cg32_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct cg_ctx *ctx = (struct cg_ctx *)ri->data;
	struct old_timespec32 kts32;
	struct timespec64 ts64;
	s64 real_ns, fake_ns;
	int dom;
	unsigned long rem;

	if (!ctx->active || regs_return_value(regs) != 0)
		return 0;

	dom = clockid_to_domain(ctx->clk, READ_ONCE(g_state.scale_realtime));
	if (dom < 0)
		return 0;

	pagefault_disable();
	rem = __copy_from_user_inatomic(&kts32, ctx->ptr, sizeof(kts32));
	pagefault_enable();
	if (rem)
		return 0;

	ts64.tv_sec = (time64_t)kts32.tv_sec;
	ts64.tv_nsec = (long)kts32.tv_nsec;
	real_ns = timespec64_to_ns(&ts64);
	fake_ns = transform_read_ns((enum clock_domain)dom, real_ns);
	ts64 = ns_to_timespec64(fake_ns);
	kts32.tv_sec = (old_time32_t)ts64.tv_sec;
	kts32.tv_nsec = (s32)ts64.tv_nsec;

	pagefault_disable();
	rem = __copy_to_user_inatomic(ctx->ptr, &kts32, sizeof(kts32));
	pagefault_enable();
	if (!rem)
		atomic64_inc(&g_hits_gettime);
	return 0;
}

static int gtod_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct pt_regs *uregs;
	struct cg_ctx *ctx = (struct cg_ctx *)ri->data;
	void __user *tv;

	ctx->active = false;
	if (!uid_match_fast() || !READ_ONCE(g_state.scale_realtime))
		return 1;

	uregs = (struct pt_regs *)regs->regs[0];
	if (!uregs)
		return 1;

	tv = is_compat_task() ? (void __user *)(unsigned long)(u32)uregs->regs[0]
			      : (void __user *)uregs->regs[0];
	if (!tv)
		return 1;

	ctx->clk = CLOCK_REALTIME;
	ctx->ptr = tv;
	ctx->active = true;
	return 0;
}

static int gtod64_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct cg_ctx *ctx = (struct cg_ctx *)ri->data;
	struct __kernel_old_timeval tv;
	struct timespec64 ts64;
	s64 real_ns, fake_ns;
	unsigned long rem;

	if (!ctx->active || regs_return_value(regs) != 0)
		return 0;
	if (!READ_ONCE(g_state.scale_realtime))
		return 0;

	pagefault_disable();
	rem = __copy_from_user_inatomic(&tv, ctx->ptr, sizeof(tv));
	pagefault_enable();
	if (rem)
		return 0;

	real_ns = (s64)tv.tv_sec * NSEC_PER_SEC + (s64)tv.tv_usec * NSEC_PER_USEC;
	fake_ns = transform_read_ns(DOM_REAL, real_ns);
	ts64 = ns_to_timespec64(fake_ns);
	tv.tv_sec = (__kernel_long_t)ts64.tv_sec;
	tv.tv_usec = (__kernel_long_t)(ts64.tv_nsec / NSEC_PER_USEC);

	pagefault_disable();
	rem = __copy_to_user_inatomic(ctx->ptr, &tv, sizeof(tv));
	pagefault_enable();
	if (!rem)
		atomic64_inc(&g_hits_gettime);
	return 0;
}

static int gtod32_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct cg_ctx *ctx = (struct cg_ctx *)ri->data;
	struct old_timeval32 tv32;
	struct timespec64 ts64;
	s64 real_ns, fake_ns;
	unsigned long rem;

	if (!ctx->active || regs_return_value(regs) != 0)
		return 0;
	if (!READ_ONCE(g_state.scale_realtime))
		return 0;

	pagefault_disable();
	rem = __copy_from_user_inatomic(&tv32, ctx->ptr, sizeof(tv32));
	pagefault_enable();
	if (rem)
		return 0;

	real_ns = (s64)tv32.tv_sec * NSEC_PER_SEC + (s64)tv32.tv_usec * NSEC_PER_USEC;
	fake_ns = transform_read_ns(DOM_REAL, real_ns);
	ts64 = ns_to_timespec64(fake_ns);
	tv32.tv_sec = (old_time32_t)ts64.tv_sec;
	tv32.tv_usec = (s32)(ts64.tv_nsec / NSEC_PER_USEC);

	pagefault_disable();
	rem = __copy_to_user_inatomic(ctx->ptr, &tv32, sizeof(tv32));
	pagefault_enable();
	if (!rem)
		atomic64_inc(&g_hits_gettime);
	return 0;
}

/* ---------- Sleep / Wait kprobes ---------- */

static int kp_do_nanosleep_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct hrtimer_sleeper *t;
	u32 mode, scale;
	ktime_t rqtp, expires;
	s64 rqtp_ns, slack_ns, real_target;
	u64 slack;
	int dom;

	BUILD_BUG_ON(offsetof(struct hrtimer_sleeper, timer.node.expires) != 24);

	if (!uid_match_fast())
		return 0;

	t = (struct hrtimer_sleeper *)regs->regs[0];
	if (!t)
		return 0;

	scale = READ_ONCE(g_state.scale_milli);
	mode = (u32)regs->regs[1];
	rqtp = hrtimer_get_softexpires(&t->timer);
	expires = hrtimer_get_expires(&t->timer);
	rqtp_ns = ktime_to_ns(rqtp);
	slack_ns = ktime_to_ns(ktime_sub(expires, rqtp));
	slack = slack_ns > 0 ? (u64)slack_ns : 0;

	if (mode & HRTIMER_MODE_REL) {
		if (READ_ONCE(g_state.scale_sleep) && scale != 0 &&
		    scale != SCALE_ONE && rqtp_ns > 0) {
			hrtimer_set_expires_range_ns(
				&t->timer,
				ns_to_ktime(scale_rel_ns(rqtp_ns, scale)),
				slack);
			atomic64_inc(&g_hits_sleep);
		}
		return 0;
	}

	if (current->restart_block.nanosleep.expires == rqtp)
		return 0;

	if (!t->timer.base)
		return 0;

	dom = clockid_to_domain(t->timer.base->clockid,
				READ_ONCE(g_state.scale_realtime));
	if (dom >= 0 &&
	    fake_to_real_ns((enum clock_domain)dom, rqtp_ns, &real_target)) {
		hrtimer_set_expires_range_ns(&t->timer,
					     ns_to_ktime(real_target), slack);
		atomic64_inc(&g_hits_sleep);
	}
	return 0;
}

static int kp_futex_pre(struct kprobe *p, struct pt_regs *regs)
{
	int op, cmd;
	ktime_t *timeout;
	u32 scale;
	s64 target_ns, now_ns, rem_ns, real_target;
	enum clock_domain dom;

	if (!uid_match_fast())
		return 0;

	timeout = (ktime_t *)regs->regs[3];
	if (!timeout)
		return 0;

	scale = READ_ONCE(g_state.scale_milli);
	op = (int)(s32)regs->regs[1];
	cmd = op & FUTEX_CMD_MASK;
	target_ns = ktime_to_ns(*timeout);

	if (cmd == FUTEX_WAIT) {
		if (READ_ONCE(g_state.scale_sleep) && scale != 0 &&
		    scale != SCALE_ONE) {
			now_ns = read_real_ns(DOM_MONO);
			rem_ns = target_ns - now_ns;
			if (rem_ns > 0) {
				*timeout = ns_to_ktime(
					now_ns + scale_rel_ns(rem_ns, scale));
				atomic64_inc(&g_hits_sleep);
			}
		}
		return 0;
	}

	if (cmd == FUTEX_WAIT_BITSET || cmd == FUTEX_LOCK_PI ||
	    cmd == FUTEX_WAIT_REQUEUE_PI) {
		if (cmd == FUTEX_LOCK_PI || (op & FUTEX_CLOCK_REALTIME)) {
			if (!READ_ONCE(g_state.scale_realtime))
				return 0;
			dom = DOM_REAL;
		} else {
			dom = DOM_MONO;
		}
		if (fake_to_real_ns(dom, target_ns, &real_target)) {
			*timeout = ns_to_ktime(real_target);
			atomic64_inc(&g_hits_sleep);
		}
	}
	return 0;
}

static int kp_epoll_wait_pre(struct kprobe *p, struct pt_regs *regs)
{
	int timeout;
	u32 scale;
	s64 scaled;

	if (!uid_match_fast() || !READ_ONCE(g_state.scale_sleep))
		return 0;

	scale = READ_ONCE(g_state.scale_milli);
	if (scale == 0 || scale == SCALE_ONE)
		return 0;

	timeout = (int)(s32)regs->regs[3];
	if (timeout <= 0)
		return 0;
	scaled = ((s64)timeout * SCALE_ONE) / (s64)scale;
	if (scaled < 1)
		scaled = 1;
	if (scaled > INT_MAX)
		scaled = INT_MAX;
	regs->regs[3] = (u64)(s64)(int)scaled;
	atomic64_inc(&g_hits_sleep);
	return 0;
}

static int kp_sys_poll_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct timespec64 *end_time;
	u32 scale;
	s64 now_ns, end_ns, rem_ns;

	if (!uid_match_fast() || !READ_ONCE(g_state.scale_sleep))
		return 0;

	scale = READ_ONCE(g_state.scale_milli);
	if (scale == 0 || scale == SCALE_ONE)
		return 0;

	end_time = (struct timespec64 *)regs->regs[2];
	if (!end_time || (end_time->tv_sec == 0 && end_time->tv_nsec == 0))
		return 0;
	now_ns = read_real_ns(DOM_MONO);
	end_ns = timespec64_to_ns(end_time);
	rem_ns = end_ns - now_ns;
	if (rem_ns > 0) {
		*end_time = ns_to_timespec64(now_ns + scale_rel_ns(rem_ns, scale));
		atomic64_inc(&g_hits_sleep);
	}
	return 0;
}

static int kp_timerfd_settime_pre(struct kprobe *p, struct pt_regs *regs)
{
	int flags;
	struct itimerspec64 *new_ts;
	u32 scale;
	s64 iv_ns, val_ns, real_target;
	bool modified = false;
	bool do_rel_scale;

	if (!uid_match_fast())
		return 0;

	flags = (int)(s32)regs->regs[1];
	new_ts = (struct itimerspec64 *)regs->regs[2];
	if (!new_ts || !itimerspec64_valid(new_ts))
		return 0;

	scale = READ_ONCE(g_state.scale_milli);
	do_rel_scale = READ_ONCE(g_state.scale_sleep) &&
		       scale != 0 && scale != SCALE_ONE;

	if (do_rel_scale &&
	    (new_ts->it_interval.tv_sec > 0 || new_ts->it_interval.tv_nsec > 0)) {
		iv_ns = timespec64_to_ns(&new_ts->it_interval);
		new_ts->it_interval = ns_to_timespec64(scale_rel_ns(iv_ns, scale));
		modified = true;
	}

	if (new_ts->it_value.tv_sec > 0 || new_ts->it_value.tv_nsec > 0) {
		val_ns = timespec64_to_ns(&new_ts->it_value);
		if (flags & TFD_TIMER_ABSTIME) {
			bool ok = false;

			if (val_ns > 1000000000000000000LL) {
				if (READ_ONCE(g_state.scale_realtime))
					ok = fake_to_real_ns(DOM_REAL, val_ns,
							     &real_target);
			} else {
				ok = fake_to_real_ns(DOM_MONO, val_ns,
						     &real_target);
				if (!ok)
					ok = fake_to_real_ns(DOM_BOOT, val_ns,
							     &real_target);
			}
			if (ok) {
				if (real_target < 1)
					real_target = 1;
				new_ts->it_value = ns_to_timespec64(real_target);
				modified = true;
			}
		} else if (do_rel_scale) {
			new_ts->it_value =
				ns_to_timespec64(scale_rel_ns(val_ns, scale));
			modified = true;
		}
	}

	if (modified)
		atomic64_inc(&g_hits_sleep);
	return 0;
}

/* ---------- Probe tables ---------- */

static struct kretprobe g_kretprobes[] = {
	{
		.kp.symbol_name = "__arm64_sys_clock_gettime",
		.entry_handler = cg64_entry,
		.handler = cg64_ret,
		.data_size = sizeof(struct cg_ctx),
		.maxactive = 64,
	},
	{
		.kp.symbol_name = "__arm64_sys_clock_gettime32",
		.entry_handler = cg64_entry,
		.handler = cg32_ret,
		.data_size = sizeof(struct cg_ctx),
		.maxactive = 64,
	},
	{
		.kp.symbol_name = "__arm64_sys_gettimeofday",
		.entry_handler = gtod_entry,
		.handler = gtod64_ret,
		.data_size = sizeof(struct cg_ctx),
		.maxactive = 64,
	},
	{
		.kp.symbol_name = "__arm64_compat_sys_gettimeofday",
		.entry_handler = gtod_entry,
		.handler = gtod32_ret,
		.data_size = sizeof(struct cg_ctx),
		.maxactive = 64,
	},
};

static struct kretprobe g_vct_kretprobes[] = {
	{
		.kp.symbol_name = "cntvct_read_handler",
		.entry_handler = vct_entry,
		.handler = vct64_ret,
		.data_size = sizeof(struct vct_ctx),
		.maxactive = 64,
	},
	{
		.kp.symbol_name = "compat_cntvct_read_handler",
		.entry_handler = vct_entry,
		.handler = vct32_ret,
		.data_size = sizeof(struct vct_ctx),
		.maxactive = 64,
	},
};

static struct kprobe g_kprobes[] = {
	{
		.symbol_name = "do_nanosleep",
		.pre_handler = kp_do_nanosleep_pre,
	},
	{
		.symbol_name = "do_futex",
		.pre_handler = kp_futex_pre,
	},
	{
		.symbol_name = "do_epoll_wait",
		.pre_handler = kp_epoll_wait_pre,
	},
	{
		.symbol_name = "do_sys_poll",
		.pre_handler = kp_sys_poll_pre,
	},
	{
		.symbol_name = "do_timerfd_settime",
		.pre_handler = kp_timerfd_settime_pre,
	},
};

static bool g_krp_ok[ARRAY_SIZE(g_kretprobes)];
static bool g_vct_krp_ok[ARRAY_SIZE(g_vct_kretprobes)];
static bool g_kp_ok[ARRAY_SIZE(g_kprobes)];

/* ---------- /proc/uid_speed interface ---------- */

static int proc_show(struct seq_file *m, void *v)
{
	unsigned long flags;
	struct uid_speed_state snap;
	s64 mono_off_ms = 0;
	size_t i;

	raw_spin_lock_irqsave(&state_lock, flags);
	snap = g_state;
	if (g_state.enabled && g_state.dom[DOM_MONO].inited) {
		s64 now_mono = read_real_ns(DOM_MONO);
		s64 fake_mono = real_to_fake_locked(DOM_MONO, now_mono);
		mono_off_ms = (fake_mono - now_mono) / NSEC_PER_MSEC;
	}
	raw_spin_unlock_irqrestore(&state_lock, flags);

	seq_printf(m, "enabled=%d\n", snap.enabled ? 1 : 0);
	seq_printf(m, "soft_off=%d\n", snap.soft_off ? 1 : 0);
	seq_printf(m, "uid=%u\n", snap.target_uid);
	seq_printf(m, "scale_milli=%u\n", snap.scale_milli);
	seq_printf(m, "scale_realtime=%d\n", snap.scale_realtime ? 1 : 0);
	seq_printf(m, "trap_cntvct=%d\n", snap.trap_cntvct ? 1 : 0);
	seq_printf(m, "scale_sleep=%d\n", snap.scale_sleep ? 1 : 0);
	seq_printf(m, "total_jump_ms=%lld\n", (long long)snap.total_jump_ms);
	seq_printf(m, "mono_offset_ms=%lld\n", (long long)mono_off_ms);
	seq_printf(m, "hits_gettime=%lld\n",
		   (long long)atomic64_read(&g_hits_gettime));
	seq_printf(m, "hits_sleep=%lld\n",
		   (long long)atomic64_read(&g_hits_sleep));
	seq_printf(m, "hits_vdso=%lld\n",
		   (long long)atomic64_read(&g_hits_vdso));
	seq_printf(m, "hits_cntvct=%lld\n",
		   (long long)atomic64_read(&g_hits_cntvct));
	seq_printf(m, "hits_sys_skip=%lld\n",
		   (long long)atomic64_read(&g_hits_sys_skip));
	seq_puts(m, "hooks=");
	for (i = 0; i < ARRAY_SIZE(g_kretprobes); i++) {
		seq_printf(m, "%s:%s ", g_kretprobes[i].kp.symbol_name,
			   g_krp_ok[i] ? "ok" : "err");
	}
	for (i = 0; i < ARRAY_SIZE(g_vct_kretprobes); i++) {
		seq_printf(m, "%s:%s ", g_vct_kretprobes[i].kp.symbol_name,
			   g_vct_krp_ok[i] ? "ok" : "err");
	}
	for (i = 0; i < ARRAY_SIZE(g_kprobes); i++) {
		seq_printf(m, "%s:%s ", g_kprobes[i].symbol_name,
			   g_kp_ok[i] ? "ok" : "err");
	}
	seq_printf(m, "android_vh_is_fpsimd_save:%s\n", g_vh_ok ? "ok" : "err");
	return 0;
}

static int proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_show, NULL);
}

static ssize_t proc_write(struct file *file, const char __user *ubuf,
			  size_t count, loff_t *ppos)
{
	char buf[224];
	char *p, *tok;
	size_t len;
	unsigned long flags;
	bool has_uid = false, has_scale = false, has_rt = false;
	bool has_vct = false, has_sleep = false, has_jump = false;
	bool force = false, rt_val = false, vct_val = true, sleep_val = true;
	bool need_sync = false, need_restore = false;
	u32 uid_val = 0, scale_val = SCALE_ONE;
	s64 jump_val = 0;

	if (count == 0 || count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';

	len = strlen(buf);
	while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' ||
			   buf[len - 1] == ' ' || buf[len - 1] == '\t'))
		buf[--len] = '\0';

	if (!len)
		return -EINVAL;

	if (!strcmp(buf, "off force") || !strcmp(buf, "0 force")) {
		raw_spin_lock_irqsave(&state_lock, flags);
		WRITE_ONCE(g_state.enabled, false);
		WRITE_ONCE(g_state.soft_off, false);
		WRITE_ONCE(g_state.trap_cntvct, true);
		WRITE_ONCE(g_state.scale_sleep, true);
		g_state.total_jump_ms = 0;
		reset_domains_locked();
		raw_spin_unlock_irqrestore(&state_lock, flags);
		on_each_cpu(restore_cntkctl_cpu, NULL, 1);
		return count;
	}

	if (!strcmp(buf, "off") || !strcmp(buf, "0")) {
		raw_spin_lock_irqsave(&state_lock, flags);
		if (g_state.enabled) {
			s64 max_fwd;

			reanchor_all_domains_locked();
			max_fwd = max_forward_offset_ns_locked();
			if (max_fwd > 100LL * NSEC_PER_MSEC) {
				WRITE_ONCE(g_state.scale_milli, SCALE_ONE);
				WRITE_ONCE(g_state.soft_off, true);
				raw_spin_unlock_irqrestore(&state_lock, flags);
				return count;
			}
		}
		WRITE_ONCE(g_state.enabled, false);
		WRITE_ONCE(g_state.soft_off, false);
		WRITE_ONCE(g_state.trap_cntvct, true);
		WRITE_ONCE(g_state.scale_sleep, true);
		g_state.total_jump_ms = 0;
		reset_domains_locked();
		raw_spin_unlock_irqrestore(&state_lock, flags);
		on_each_cpu(restore_cntkctl_cpu, NULL, 1);
		return count;
	}

	if (!strcmp(buf, "reset")) {
		raw_spin_lock_irqsave(&state_lock, flags);
		WRITE_ONCE(g_state.enabled, false);
		WRITE_ONCE(g_state.soft_off, false);
		WRITE_ONCE(g_state.scale_milli, SCALE_ONE);
		WRITE_ONCE(g_state.scale_realtime, false);
		WRITE_ONCE(g_state.trap_cntvct, true);
		WRITE_ONCE(g_state.scale_sleep, true);
		g_state.total_jump_ms = 0;
		reset_domains_locked();
		raw_spin_unlock_irqrestore(&state_lock, flags);
		atomic64_set(&g_hits_gettime, 0);
		atomic64_set(&g_hits_sleep, 0);
		atomic64_set(&g_hits_vdso, 0);
		atomic64_set(&g_hits_cntvct, 0);
		atomic64_set(&g_hits_sys_skip, 0);
		on_each_cpu(restore_cntkctl_cpu, NULL, 1);
		return count;
	}

	p = buf;
	while ((tok = strsep(&p, " \t")) != NULL) {
		char *val_str;

		if (!*tok)
			continue;
		if (!strcmp(tok, "force")) {
			force = true;
			continue;
		}
		if (!strcmp(tok, "uid")) {
			val_str = strsep(&p, " \t");
			if (!val_str || kstrtouint(val_str, 10, &uid_val))
				return -EINVAL;
			has_uid = true;
		} else if (!strcmp(tok, "scale")) {
			val_str = strsep(&p, " \t");
			if (!val_str || kstrtouint(val_str, 10, &scale_val))
				return -EINVAL;
			if (scale_val != 0 &&
			    (scale_val < SCALE_MIN || scale_val > SCALE_MAX))
				return -EINVAL;
			has_scale = true;
		} else if (!strcmp(tok, "realtime")) {
			u32 tmp;

			val_str = strsep(&p, " \t");
			if (!val_str || kstrtouint(val_str, 10, &tmp) || tmp > 1)
				return -EINVAL;
			rt_val = (tmp == 1);
			has_rt = true;
		} else if (!strcmp(tok, "vct")) {
			u32 tmp;

			val_str = strsep(&p, " \t");
			if (!val_str || kstrtouint(val_str, 10, &tmp) || tmp > 1)
				return -EINVAL;
			vct_val = (tmp == 1);
			has_vct = true;
		} else if (!strcmp(tok, "sleep")) {
			u32 tmp;

			val_str = strsep(&p, " \t");
			if (!val_str || kstrtouint(val_str, 10, &tmp) || tmp > 1)
				return -EINVAL;
			sleep_val = (tmp == 1);
			has_sleep = true;
		} else if (!strcmp(tok, "jump")) {
			val_str = strsep(&p, " \t");
			if (!val_str || kstrtos64(val_str, 10, &jump_val))
				return -EINVAL;
			has_jump = true;
		} else {
			return -EINVAL;
		}
	}

	if (!has_uid && !has_scale && !has_rt && !has_vct && !has_sleep &&
	    !has_jump)
		return -EINVAL;

	if (has_uid && !force && (uid_val == 0 || uid_val == 1000)) {
		pr_warn("uid_speed: refusing privileged uid %u without 'force'\n",
			uid_val);
		return -EPERM;
	}

	if (has_jump && jump_val < 0 && !force) {
		pr_warn("uid_speed: refusing negative jump %lld without 'force'\n",
			(long long)jump_val);
		return -EPERM;
	}

	raw_spin_lock_irqsave(&state_lock, flags);
	if (has_jump && !g_state.enabled && !has_uid) {
		raw_spin_unlock_irqrestore(&state_lock, flags);
		return -EINVAL;
	}
	if (has_uid && (!g_state.enabled || g_state.target_uid != uid_val)) {
		reset_domains_locked();
		g_state.total_jump_ms = 0;
		WRITE_ONCE(g_state.target_uid, uid_val);
		need_sync = true;
	} else if (g_state.enabled &&
		   (has_scale || has_rt || has_vct || has_sleep)) {
		reanchor_all_domains_locked();
	}
	if (has_scale)
		WRITE_ONCE(g_state.scale_milli, scale_val);
	if (has_rt)
		WRITE_ONCE(g_state.scale_realtime, rt_val);
	if (has_sleep)
		WRITE_ONCE(g_state.scale_sleep, sleep_val);
	if (has_vct) {
		WRITE_ONCE(g_state.trap_cntvct, vct_val);
		if (!vct_val) {
			g_state.dom[DOM_CNTVCT].inited = false;
			g_state.dom[DOM_CNTVCT].last_fake_ns = 0;
			need_restore = true;
		} else if (g_state.enabled || has_uid) {
			need_sync = true;
		}
	}
	if (has_uid || g_state.enabled)
		WRITE_ONCE(g_state.enabled, true);
	if (has_uid || has_scale || has_jump)
		WRITE_ONCE(g_state.soft_off, false);
	if (has_jump && jump_val != 0)
		apply_time_jump_locked(jump_val);
	raw_spin_unlock_irqrestore(&state_lock, flags);

	if (need_restore)
		on_each_cpu(restore_cntkctl_cpu, NULL, 1);
	else if (need_sync)
		on_each_cpu(sync_cntkctl_cpu, NULL, 1);

	return count;
}

static const struct proc_ops g_proc_ops = {
	.proc_open    = proc_open,
	.proc_read    = seq_read,
	.proc_write   = proc_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

/* ---------- Init / Exit ---------- */

static void unregister_all_probes(void)
{
	int i;

	for (i = ARRAY_SIZE(g_kprobes) - 1; i >= 0; i--) {
		if (g_kp_ok[i]) {
			unregister_kprobe(&g_kprobes[i]);
			g_kp_ok[i] = false;
		}
	}
	for (i = ARRAY_SIZE(g_vct_kretprobes) - 1; i >= 0; i--) {
		if (g_vct_krp_ok[i]) {
			unregister_kretprobe(&g_vct_kretprobes[i]);
			g_vct_krp_ok[i] = false;
		}
	}
	for (i = ARRAY_SIZE(g_kretprobes) - 1; i >= 0; i--) {
		if (g_krp_ok[i]) {
			unregister_kretprobe(&g_kretprobes[i]);
			g_krp_ok[i] = false;
		}
	}
}

static int __init uid_speed_init(void)
{
	int ret;
	size_t i;

	for (i = 0; i < ARRAY_SIZE(g_kretprobes); i++) {
		ret = register_kretprobe(&g_kretprobes[i]);
		if (ret < 0) {
			pr_err("uid_speed: register_kretprobe(%s) failed: %d\n",
			       g_kretprobes[i].kp.symbol_name, ret);
			goto err_probes;
		}
		g_krp_ok[i] = true;
	}

	for (i = 0; i < ARRAY_SIZE(g_vct_kretprobes); i++) {
		ret = register_kretprobe(&g_vct_kretprobes[i]);
		if (ret < 0) {
			pr_err("uid_speed: register_kretprobe(%s) failed: %d\n",
			       g_vct_kretprobes[i].kp.symbol_name, ret);
			goto err_probes;
		}
		g_vct_krp_ok[i] = true;
	}

	for (i = 0; i < ARRAY_SIZE(g_kprobes); i++) {
		ret = register_kprobe(&g_kprobes[i]);
		if (ret < 0) {
			pr_err("uid_speed: register_kprobe(%s) failed: %d\n",
			       g_kprobes[i].symbol_name, ret);
			goto err_probes;
		}
		g_kp_ok[i] = true;
	}

	ret = register_trace_android_vh_is_fpsimd_save(vh_is_fpsimd_save, NULL);
	if (ret < 0) {
		pr_err("uid_speed: register_trace_android_vh_is_fpsimd_save failed: %d\n",
		       ret);
		goto err_probes;
	}
	g_vh_ok = true;

	g_proc_entry = proc_create(PROC_NAME, 0600, NULL, &g_proc_ops);
	if (!g_proc_entry) {
		pr_err("uid_speed: proc_create(/proc/%s) failed\n", PROC_NAME);
		ret = -ENOMEM;
		goto err_vh;
	}

	pr_info("uid_speed: loaded (Stage 3.5 64+32bit vDSO + runtime-thread isolation + safe soft_off ready)\n");
	return 0;

err_vh:
	unregister_trace_android_vh_is_fpsimd_save(vh_is_fpsimd_save, NULL);
	g_vh_ok = false;
	synchronize_rcu();
	on_each_cpu(restore_cntkctl_cpu, NULL, 1);
err_probes:
	unregister_all_probes();
	return ret;
}

static void __exit uid_speed_exit(void)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&state_lock, flags);
	WRITE_ONCE(g_state.enabled, false);
	WRITE_ONCE(g_state.trap_cntvct, false);
	reset_domains_locked();
	raw_spin_unlock_irqrestore(&state_lock, flags);

	if (g_proc_entry) {
		proc_remove(g_proc_entry);
		g_proc_entry = NULL;
	}
	if (g_vh_ok) {
		unregister_trace_android_vh_is_fpsimd_save(vh_is_fpsimd_save, NULL);
		g_vh_ok = false;
	}
	synchronize_rcu();
	on_each_cpu(restore_cntkctl_cpu, NULL, 1);
	unregister_all_probes();

	pr_info("uid_speed: unloaded cleanly (gettime=%lld, sleep=%lld, vdso=%lld, cntvct=%lld)\n",
		(long long)atomic64_read(&g_hits_gettime),
		(long long)atomic64_read(&g_hits_sleep),
		(long long)atomic64_read(&g_hits_vdso),
		(long long)atomic64_read(&g_hits_cntvct));
}

module_init(uid_speed_init);
module_exit(uid_speed_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("4lert");
MODULE_DESCRIPTION("Per-UID time, sleep, vDSO and CNTVCT_EL0 virtualization for GKI 5.10");
