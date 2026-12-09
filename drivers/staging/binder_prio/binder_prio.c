// SPDX-License-Identifier: GPL-2.0-only
/*
 * binder_prio - binder RT priority boost for UI and display paths.
 *
 * Ported from the Xiaomi binder_prio module (as carried in the Melt 5.10
 * tree) to android15-6.6, with the launcher list extended for AOSP ROMs.
 *
 * 6.6 has no android_vh_binder_priority_skip hook, so "keep RT binder
 * threads RT" is done from android_vh_binder_transaction_priority: for an
 * RT receiving thread the transaction is marked as already prioritised,
 * with its current priority saved, which is what the 5.10 skip did.
 */

#define pr_fmt(fmt) "binder_prio: " fmt

#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/sched.h>
#include <linux/sched/prio.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <trace/hooks/binder.h>
#include <uapi/linux/android/binder.h>
#include <uapi/linux/sched/types.h>

#include "../../android/binder_internal.h"

/* For vendor.qti.hardware.display.composer-service */
static uint __read_mostly set_rt_hwc = IS_ENABLED(CONFIG_BINDER_PRIO_RT_HWC);
module_param(set_rt_hwc, uint, 0644);
MODULE_PARM_DESC(set_rt_hwc, "Boost composer -> SurfaceFlinger binder calls");

#ifdef CONFIG_BINDER_PRIO_DEBUG
static uint __read_mostly debug;
module_param(debug, uint, 0644);
#endif

/* SCHED_FIFO at kernel prio 98, as in the original module */
#define BINDER_PRIO_RT_PRIO	98

static struct binder_priority home_saved_priority = { SCHED_NORMAL, 120 };

/*
 * Task comms are at most 15 chars; ART keeps the last 15 chars of long
 * process names (com.android.systemui -> "ndroid.systemui").
 */
static const char * const launcher_name[] = {
	"com.miui.home",
	".globallauncher",	/* com.mi.android.globallauncher */
	"droid.launcher3",	/* com.android.launcher3 (Launcher3/QuickStep) */
	"s.nexuslauncher",	/* com.google.android.apps.nexuslauncher */
};

static const char * const task_name[] = {
	"ndroid.systemui",	/* com.android.systemui */
	"cameraserver",
	"rsonalassistant",	/* com.miui.personalassistant */
};

static inline bool bp_rt_policy(int policy)
{
	return policy == SCHED_FIFO || policy == SCHED_RR;
}

static inline bool bp_prefix(const char *comm, const char *name)
{
	return !strncmp(comm, name, strlen(name));
}

static bool bp_is_launcher(const char *comm)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(launcher_name); i++)
		if (bp_prefix(comm, launcher_name[i]))
			return true;
	return false;
}

static inline int bp_to_userspace_prio(int policy, int kernel_priority)
{
	if (bp_rt_policy(policy))
		return MAX_RT_PRIO - 1 - kernel_priority;
	return PRIO_TO_NICE(kernel_priority);
}

static bool bp_is_hwc(const char *gl_comm)
{
	/*
	 * The composer HAL shows up as "vendor.qti.hard" (exec basename) or
	 * "composer-servic" (renamed); the caller also checks that the
	 * target is SurfaceFlinger.
	 */
	return bp_prefix(gl_comm, "composer-servic") ||
	       bp_prefix(gl_comm, "vendor.qti.hard");
}

static bool set_binder_rt_task(struct binder_transaction *t)
{
	struct task_struct *from, *to;
	const char *comm, *gl_comm;
	int i;

	if (!t || !t->from || !t->to_proc || (t->flags & TF_ONE_WAY))
		return false;

	from = t->from->task;
	to = t->to_proc->tsk;
	if (!from || !to)
		return false;

	comm = from->comm;
	gl_comm = from->group_leader->comm;

	if (!bp_rt_policy(from->policy)) {
		if (set_rt_hwc && bp_is_hwc(gl_comm) &&
		    bp_prefix(to->comm, "surfaceflinger"))
			goto yes;
		return false;
	}

	if (bp_is_launcher(gl_comm) && bp_prefix(comm, "RenderThread") &&
	    bp_prefix(to->comm, "surfaceflinger"))
		goto yes;
	if (bp_prefix(gl_comm, "surfaceflinger") && bp_prefix(comm, "passBlur"))
		goto yes;
	if (bp_prefix(gl_comm, "cameraserver") && bp_prefix(comm, "C3Dev-") &&
	    strstr(comm, "-ReqQ"))
		goto yes;
	/*
	 * wmshell.main and wmshell.splashscreen threads are defined in
	 * com.android.wm.shell.dagger.WMShellConcurrencyModule.
	 */
	if (bp_prefix(comm, "wmshell.main") || bp_prefix(comm, "ll.splashscreen"))
		goto yes;
	if (from->pid == from->tgid) {
		if (bp_is_launcher(comm))
			goto yes;
		for (i = 0; i < ARRAY_SIZE(task_name); i++)
			if (bp_prefix(comm, task_name[i]))
				goto yes;
	}

	return false;

yes:
#ifdef CONFIG_BINDER_PRIO_DEBUG
	if (debug)
		pr_info("%s: tid: %d, from_task: %s, from_task_gl: %s; to_task: %s\n",
			__func__, from->pid, comm, gl_comm, to->comm);
#endif
	return true;
}

static void binder_prio_set_priority_handler(void *data,
					     struct binder_transaction *t,
					     struct task_struct *task)
{
	struct sched_param params;
	struct binder_priority desired;
	struct binder_node *target_node;

	if (!t || !task || !t->buffer)
		return;

	target_node = t->buffer->target_node;
	if (!target_node)
		return;

	desired.prio = target_node->min_priority;
	desired.sched_policy = target_node->sched_policy;
	if (set_binder_rt_task(t)) {
		desired.sched_policy = SCHED_FIFO;
		desired.prio = BINDER_PRIO_RT_PRIO;
	}

	if (bp_rt_policy(desired.sched_policy) &&
	    task->policy != desired.sched_policy) {
		params.sched_priority =
			bp_to_userspace_prio(desired.sched_policy, desired.prio);
		sched_setscheduler_nocheck(task,
					   desired.sched_policy | SCHED_RESET_ON_FORK,
					   &params);
	}
}

static void binder_prio_trans_handler(void *data, struct binder_proc *target_proc,
				      struct binder_proc *proc,
				      struct binder_thread *thread,
				      struct binder_transaction_data *tr)
{
	struct task_struct *tsk;

	if (!target_proc || !target_proc->tsk)
		return;

	tsk = target_proc->tsk;
	if (bp_prefix(tsk->comm, "surfaceflinger")) {
		if (thread && proc && tr && thread->transaction_stack &&
		    !(thread->transaction_stack->flags & TF_ONE_WAY)) {
			target_proc->default_priority.sched_policy = SCHED_FIFO;
			target_proc->default_priority.prio = BINDER_PRIO_RT_PRIO;
		}
	} else if (bp_is_launcher(tsk->comm)) {
		if (bp_rt_policy(tsk->policy)) {
			if (!bp_rt_policy(target_proc->default_priority.sched_policy)) {
				home_saved_priority = target_proc->default_priority;
				target_proc->default_priority.sched_policy = SCHED_FIFO;
				target_proc->default_priority.prio = BINDER_PRIO_RT_PRIO;
			}
		} else if (bp_rt_policy(target_proc->default_priority.sched_policy)) {
			target_proc->default_priority = home_saved_priority;
		}
	}
}

/* Keep an RT binder thread at its RT priority (5.10 priority_skip). */
static void binder_prio_transaction_priority_handler(void *data,
						     struct binder_thread *thread,
						     struct binder_transaction *t)
{
	struct task_struct *task;

	if (!thread || !t || t->set_priority_called)
		return;

	task = thread->task;
	if (!task || !bp_rt_policy(task->policy))
		return;

	spin_lock(&thread->prio_lock);
	if (thread->prio_state != BINDER_PRIO_PENDING) {
		t->saved_priority.sched_policy = task->policy;
		t->saved_priority.prio = task->normal_prio;
		t->set_priority_called = true;
	}
	spin_unlock(&thread->prio_lock);
}

static int __init binder_prio_init(void)
{
	int ret;

	ret = register_trace_android_vh_binder_set_priority(
			binder_prio_set_priority_handler, NULL);
	if (ret)
		goto err;
	ret = register_trace_android_vh_binder_trans(
			binder_prio_trans_handler, NULL);
	if (ret)
		goto err_set;
	ret = register_trace_android_vh_binder_transaction_priority(
			binder_prio_transaction_priority_handler, NULL);
	if (ret)
		goto err_trans;

	pr_info("init, set_rt_hwc=%u\n", set_rt_hwc);
	return 0;

err_trans:
	unregister_trace_android_vh_binder_trans(binder_prio_trans_handler, NULL);
err_set:
	unregister_trace_android_vh_binder_set_priority(
			binder_prio_set_priority_handler, NULL);
err:
	pr_err("failed to register binder hooks: %d\n", ret);
	return ret;
}
late_initcall(binder_prio_init);

MODULE_DESCRIPTION("Binder RT priority boost for UI and display paths");
MODULE_LICENSE("GPL");
