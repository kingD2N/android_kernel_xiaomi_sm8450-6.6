// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2024 Xiaomi Ltd.
 *
 * Asynchronous slab shrinking. Ported to android15-6.6 from the copy in the
 * Melt 5.10 tree; the request handoff now holds a memcg reference and a
 * busy thread makes the caller shrink synchronously instead of skipping.
 */
#define pr_fmt(fmt) "shrink_async: " fmt

#include <linux/atomic.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/freezer.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/memcontrol.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/swap.h>
#include <linux/wait.h>
#include <trace/hooks/vmscan.h>

#define SHRINK_SLABD_NAME "kshrink_slabd"

/* Exported by mm/vmscan.c in the Android common kernel. */
extern unsigned long shrink_slab(gfp_t gfp_mask, int nid,
				 struct mem_cgroup *memcg, int priority);

enum {
	SLABD_IDLE,
	SLABD_FILLING,
	SLABD_READY,
};

static struct task_struct *shrink_slabd_tsk;
static bool async_shrink_slabd_setup;
static DECLARE_WAIT_QUEUE_HEAD(shrink_slabd_wait);

static struct async_slabd_parameter {
	struct mem_cgroup *memcg;
	gfp_t gfp_mask;
	atomic_t state;
	int nid;
	int priority;
} asp = {
	.state = ATOMIC_INIT(SLABD_IDLE),
};

static bool slabd_memcg_get(struct mem_cgroup *memcg)
{
#ifdef CONFIG_MEMCG
	if (memcg && !mem_cgroup_is_root(memcg))
		return css_tryget(&memcg->css);
#endif
	return true;
}

static void slabd_memcg_put(struct mem_cgroup *memcg)
{
#ifdef CONFIG_MEMCG
	if (memcg && !mem_cgroup_is_root(memcg))
		css_put(&memcg->css);
#endif
}

static bool wakeup_shrink_slabd(gfp_t gfp_mask, int nid,
				struct mem_cgroup *memcg, int priority)
{
	if (atomic_cmpxchg(&asp.state, SLABD_IDLE, SLABD_FILLING) != SLABD_IDLE)
		return false;

	if (!slabd_memcg_get(memcg)) {
		atomic_set(&asp.state, SLABD_IDLE);
		return false;
	}

	asp.gfp_mask = gfp_mask;
	asp.nid = nid;
	asp.memcg = memcg;
	asp.priority = priority;
	atomic_set_release(&asp.state, SLABD_READY);

	wake_up_interruptible(&shrink_slabd_wait);
	return true;
}

/* Keep the thread off the fastest cluster (the prime core on SM8450). */
static void set_async_slabd_cpus(void)
{
	static bool done;
	struct cpumask mask;
	struct cpufreq_policy *policy;
	unsigned int cpu, max_freq = 0;

	if (likely(done))
		return;

	cpumask_copy(&mask, cpumask_of_node(numa_node_id()));
	for_each_possible_cpu(cpu) {
		policy = cpufreq_cpu_get(cpu);
		if (!policy)
			continue;
		if (policy->cpuinfo.max_freq > max_freq)
			max_freq = policy->cpuinfo.max_freq;
		cpufreq_cpu_put(policy);
	}
	if (!max_freq)
		return;

	for_each_possible_cpu(cpu) {
		policy = cpufreq_cpu_get(cpu);
		if (!policy)
			continue;
		if (policy->cpuinfo.max_freq == max_freq)
			cpumask_clear_cpu(cpu, &mask);
		cpufreq_cpu_put(policy);
	}

	if (!cpumask_empty(&mask)) {
		set_cpus_allowed_ptr(current, &mask);
		done = true;
	}
}

static int kshrink_slabd_func(void *p)
{
	/*
	 * Like kswapd, we may need a little memory to free memory, and must
	 * never recurse into direct reclaim.
	 */
	current->flags |= PF_MEMALLOC | PF_KSWAPD;
	set_freezable();

	while (!kthread_should_stop()) {
		wait_event_freezable(shrink_slabd_wait,
				     atomic_read_acquire(&asp.state) == SLABD_READY ||
				     kthread_should_stop());
		if (atomic_read_acquire(&asp.state) != SLABD_READY)
			continue;

		set_async_slabd_cpus();

		shrink_slab(asp.gfp_mask, asp.nid, asp.memcg, asp.priority);
		slabd_memcg_put(asp.memcg);
		asp.memcg = NULL;
		atomic_set_release(&asp.state, SLABD_IDLE);
	}
	current->flags &= ~(PF_MEMALLOC | PF_KSWAPD);

	return 0;
}

static void should_shrink_async(void *data, gfp_t gfp_mask, int nid,
				struct mem_cgroup *memcg, int priority,
				bool *bypass)
{
	static unsigned long prev_jiffies;
	unsigned long curr_jiffies, diff_jiffies;

	if (unlikely(!READ_ONCE(async_shrink_slabd_setup)))
		return;
	if (current == shrink_slabd_tsk)
		return;

	curr_jiffies = jiffies;
	diff_jiffies = curr_jiffies - READ_ONCE(prev_jiffies);
	WRITE_ONCE(prev_jiffies, curr_jiffies);

	/* Back-to-back shrinks (sustained pressure) stay synchronous. */
	if (diff_jiffies < HZ)
		return;

	if (wakeup_shrink_slabd(gfp_mask, nid, memcg, priority))
		*bypass = true;
}

static int __init shrink_async_init(void)
{
	struct task_struct *tsk;
	int ret;

	tsk = kthread_run(kshrink_slabd_func, NULL, SHRINK_SLABD_NAME);
	if (IS_ERR(tsk)) {
		pr_err("failed to start %s: %ld\n", SHRINK_SLABD_NAME, PTR_ERR(tsk));
		return PTR_ERR(tsk);
	}
	shrink_slabd_tsk = tsk;

	ret = register_trace_android_vh_shrink_slab_bypass(should_shrink_async, NULL);
	if (ret) {
		pr_err("register_trace_android_vh_shrink_slab_bypass failed: %d\n", ret);
		kthread_stop(tsk);
		shrink_slabd_tsk = NULL;
		return ret;
	}

	WRITE_ONCE(async_shrink_slabd_setup, true);
	pr_info("kshrink_slabd started\n");
	return 0;
}
late_initcall(shrink_async_init);

MODULE_DESCRIPTION("Asynchronous slab shrinking");
MODULE_LICENSE("GPL v2");
