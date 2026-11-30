// SPDX-License-Identifier: GPL-2.0
/*
 * STAGE 3B ONLY (ADR-001 boot ladder): bring the phone back to fastboot.
 *
 * Without a working display nothing shows whether a test boot is stuck,
 * and adb on 4.14 is unproven. After "minutes" (default 15) the kernel
 * syncs, remounts everything read-only (as SysRq s/u) and restarts with
 * the command "bootloader", the same request as "adb reboot bootloader".
 * Writing 1 to /sys/module/op3_stage_timer/parameters/cancel over adb
 * stops it.
 *
 * Diagnostics (stage 3b run 2): 2 and 5 minutes after boot it prints the
 * kernel stacks of ueventd and init and of every task in D state, because
 * run 1 hung in the ueventd coldboot for 953 s without a trace. Reads
 * only kernel state.
 */
#include <linux/cpufreq.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/sched/mm.h>
#include <linux/sched/task_stack.h>
#include <linux/reboot.h>
#include <linux/sched.h>
#include <linux/sched/debug.h>
#include <linux/sched/signal.h>
#include <linux/string.h>
#include <linux/workqueue.h>

static bool cancel;
module_param(cancel, bool, 0644);
MODULE_PARM_DESC(cancel, "1 = do not restart into the bootloader");

static unsigned int minutes = 15;
module_param(minutes, uint, 0444);

/* stage 3c run 10: keep dumping every 3 min (2, 5, 8, 11, 14), also after cancel */
static unsigned int diag_rounds = 5;
module_param(diag_rounds, uint, 0644);

static void op3_stage_timer_fire(struct work_struct *work)
{
	if (READ_ONCE(cancel)) {
		pr_info("op3_stage_timer: cancelled, not restarting\n");
		return;
	}
	pr_emerg("op3_stage_timer: %u min reached: sync, remount read-only, reboot bootloader\n",
		 minutes);
	emergency_sync();
	emergency_remount();
	msleep(5000);
	kernel_restart("bootloader");
}
static DECLARE_DELAYED_WORK(op3_stage_timer_work, op3_stage_timer_fire);

static void op3_stage_timer_diag(struct work_struct *work);
static DECLARE_DELAYED_WORK(op3_stage_diag_work, op3_stage_timer_diag);
static int op3_stage_diag_round;

/* where in its binary is a busy user task? (saved user PC/LR, VMA file) */
static void op3_where(unsigned long addr, char *out, size_t len,
		      struct mm_struct *mm)
{
	struct vm_area_struct *v = find_vma(mm, addr);
	char buf[96];
	char *name;

	if (!v || v->vm_start > addr || !v->vm_file) {
		snprintf(out, len, "0x%lx anon", addr);
		return;
	}
	name = file_path(v->vm_file, buf, sizeof(buf));
	snprintf(out, len, "%s+0x%lx", IS_ERR(name) ? "?" : name,
		 addr - v->vm_start + (v->vm_pgoff << PAGE_SHIFT));
}

static void op3_sample_user(struct task_struct *t)
{
	char a[128], b[128];
	struct mm_struct *mm;
	struct pt_regs *regs;
	int i;

	mm = get_task_mm(t);
	if (!mm)
		return;
	for (i = 0; i < 8; i++) {
		regs = task_pt_regs(t);
		if (down_read_trylock(&mm->mmap_sem)) {
			op3_where(regs->pc, a, sizeof(a), mm);
			op3_where(regs->regs[30], b, sizeof(b), mm);
			up_read(&mm->mmap_sem);
			pr_info("op3_stage_timer: pc %s %d: %s lr %s\n",
				t->comm, t->pid, a, b);
		}
		msleep(250);
	}
	mmput(mm);
}

static void op3_stage_timer_diag(struct work_struct *work)
{
	struct task_struct *busy[8];
	int nbusy = 0, i;
	struct task_struct *g, *t;

	pr_info("op3_stage_timer: diag %d: ueventd/init stacks\n",
		op3_stage_diag_round);
	rcu_read_lock();
	for_each_process_thread(g, t) {
		if (t->pid == 1 || !strcmp(t->comm, "ueventd") ||
		    !strcmp(t->comm, "init"))
			sched_show_task(t);
	}
	rcu_read_unlock();
	pr_info("op3_stage_timer: diag %d: running tasks (pid ppid utime_ms stime_ms), cpu0 %u kHz, cpu2 %u kHz\n",
		op3_stage_diag_round, cpufreq_quick_get(0), cpufreq_quick_get(2));
	rcu_read_lock();
	for_each_process_thread(g, t) {
		if (t->state == TASK_RUNNING) {
			pr_info("op3_stage_timer: R %-16s %d tgid %d %d %llu %llu\n",
				t->comm, t->pid, t->tgid,
				task_tgid_nr(t->real_parent),
				div_u64(t->utime, NSEC_PER_MSEC),
				div_u64(t->stime, NSEC_PER_MSEC));
			if (t->mm && nbusy < ARRAY_SIZE(busy)) {
				get_task_struct(t);
				busy[nbusy++] = t;
			}
		}
	}
	rcu_read_unlock();
	for (i = 0; i < nbusy; i++) {
		op3_sample_user(busy[i]);
		put_task_struct(busy[i]);
	}
	pr_info("op3_stage_timer: diag %d: tasks in D state\n",
		op3_stage_diag_round);
	show_state_filter(TASK_UNINTERRUPTIBLE);
	pr_info("op3_stage_timer: diag %d: end\n", op3_stage_diag_round);

	if (++op3_stage_diag_round < READ_ONCE(diag_rounds))
		schedule_delayed_work(&op3_stage_diag_work,
				      msecs_to_jiffies(3 * 60 * 1000));
}

static int __init op3_stage_timer_init(void)
{
	pr_info("op3_stage_timer: armed, reboot to the bootloader in %u min unless cancelled\n",
		minutes);
	schedule_delayed_work(&op3_stage_timer_work,
			      msecs_to_jiffies(minutes * 60 * 1000));
	schedule_delayed_work(&op3_stage_diag_work,
			      msecs_to_jiffies(2 * 60 * 1000));
	return 0;
}
late_initcall(op3_stage_timer_init);
