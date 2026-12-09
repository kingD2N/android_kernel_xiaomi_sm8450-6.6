// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020-2021, The Linux Foundation. All rights reserved.
 *
 * Asynchronous reclaim of folios whose rmap lock was contended. Ported to
 * the folio based android15-6.6 hooks from the copy in the Melt 5.10 tree.
 * The two private page flags use the PG_oem_reserved bits, which 6.6 keeps
 * inside PAGEFLAGS_MASK, so they are cleared when a page is freed.
 */
#define pr_fmt(fmt) "kshrink_lruvecd: " fmt

#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/freezer.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/mm_inline.h>
#include <linux/module.h>
#include <linux/page-flags.h>
#include <linux/proc_fs.h>
#include <linux/rwsem.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/swap.h>
#include <trace/hooks/vmscan.h>

/* Folios queued for the thread at most (16 MiB of 4 KiB pages). */
#define SHRINK_LRUVECD_HIGH	0x1000

#define PG_nolockdelay		PG_oem_reserved_1
#define PG_skiped_lock		PG_oem_reserved_2

static inline void folio_set_nolockdelay(struct folio *folio)
{
	set_bit(PG_nolockdelay, &folio->flags);
}

static inline void folio_clear_nolockdelay(struct folio *folio)
{
	clear_bit(PG_nolockdelay, &folio->flags);
}

static inline bool folio_test_clear_nolockdelay(struct folio *folio)
{
	return test_and_clear_bit(PG_nolockdelay, &folio->flags);
}

static inline void folio_set_skiped_lock(struct folio *folio)
{
	set_bit(PG_skiped_lock, &folio->flags);
}

static inline void folio_clear_skiped_lock(struct folio *folio)
{
	clear_bit(PG_skiped_lock, &folio->flags);
}

static inline bool folio_test_skiped_lock(struct folio *folio)
{
	return test_bit(PG_skiped_lock, &folio->flags);
}

static inline bool folio_test_clear_skiped_lock(struct folio *folio)
{
	return test_and_clear_bit(PG_skiped_lock, &folio->flags);
}

static LIST_HEAD(lru_inactive);
static DEFINE_SPINLOCK(l_inactive_lock);
static DECLARE_WAIT_QUEUE_HEAD(shrink_lruvec_wait);
static bool async_shrink_lruvec_setup;
static struct task_struct *shrink_lruvec_tsk;
static atomic_t shrink_lruvec_runnable = ATOMIC_INIT(0);
static unsigned long shrink_lruvec_pages;
static unsigned long shrink_lruvec_pages_max;
static unsigned long shrink_lruvec_handle_pages;

static inline bool process_is_shrink_lruvecd(struct task_struct *tsk)
{
	return tsk == shrink_lruvec_tsk;
}

/* Keep the thread off the fastest cluster (the prime core on SM8450). */
static void set_shrink_lruvecd_cpus(void)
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

static int shrink_lruvecd(void *p)
{
	LIST_HEAD(tmp_lru_inactive);
	struct folio *folio, *next;

	current->flags |= PF_MEMALLOC | PF_KSWAPD;
	set_freezable();

	while (!kthread_should_stop()) {
		wait_event_freezable(shrink_lruvec_wait,
				     atomic_read(&shrink_lruvec_runnable) == 1 ||
				     kthread_should_stop());

		set_shrink_lruvecd_cpus();

		for (;;) {
			spin_lock_irq(&l_inactive_lock);
			if (list_empty(&lru_inactive)) {
				atomic_set(&shrink_lruvec_runnable, 0);
				spin_unlock_irq(&l_inactive_lock);
				break;
			}
			list_for_each_entry_safe(folio, next, &lru_inactive, lru) {
				list_move(&folio->lru, &tmp_lru_inactive);
				shrink_lruvec_pages -= folio_nr_pages(folio);
				shrink_lruvec_handle_pages += folio_nr_pages(folio);
			}
			spin_unlock_irq(&l_inactive_lock);

			/* Takes the rmap locks normally: we may block here. */
			reclaim_pages(&tmp_lru_inactive, true);
			cond_resched();
		}
	}

	current->flags &= ~(PF_MEMALLOC | PF_KSWAPD);
	return 0;
}

static void handle_failed_folio_trylock(void *data, struct list_head *folio_list)
{
	struct folio *folio, *next;
	bool queued = false;
	LIST_HEAD(tmp_lru_inactive);

	if (unlikely(!READ_ONCE(async_shrink_lruvec_setup)))
		return;
	if (list_empty(folio_list))
		return;

	list_for_each_entry_safe(folio, next, folio_list, lru) {
		folio_clear_nolockdelay(folio);
		if (unlikely(folio_test_clear_skiped_lock(folio))) {
			/* rmap trylock failed and the folio was skipped */
			folio_clear_active(folio);
			list_move(&folio->lru, &tmp_lru_inactive);
		}
	}

	if (likely(list_empty(&tmp_lru_inactive)))
		return;

	spin_lock_irq(&l_inactive_lock);
	list_for_each_entry_safe(folio, next, &tmp_lru_inactive, lru) {
		if (shrink_lruvec_pages > SHRINK_LRUVECD_HIGH) {
			/* Full: hand the rest back to the caller's list. */
			list_move(&folio->lru, folio_list);
			continue;
		}
		list_move(&folio->lru, &lru_inactive);
		shrink_lruvec_pages += folio_nr_pages(folio);
		if (shrink_lruvec_pages > shrink_lruvec_pages_max)
			shrink_lruvec_pages_max = shrink_lruvec_pages;
		queued = true;
	}
	spin_unlock_irq(&l_inactive_lock);

	if (!queued)
		return;

	if (atomic_cmpxchg(&shrink_lruvec_runnable, 0, 1) == 0)
		wake_up_interruptible(&shrink_lruvec_wait);
}

static void folio_trylock_set(void *data, struct folio *folio)
{
	if (unlikely(!READ_ONCE(async_shrink_lruvec_setup)))
		return;

	folio_clear_skiped_lock(folio);

	if (unlikely(process_is_shrink_lruvecd(current))) {
		folio_clear_nolockdelay(folio);
		return;
	}

	folio_set_nolockdelay(folio);
}

static void do_folio_trylock(void *data, struct folio *folio,
			     struct rw_semaphore *sem, bool *got_lock, bool *skip)
{
	if (unlikely(!READ_ONCE(async_shrink_lruvec_setup)))
		return;

	if (!folio_test_clear_nolockdelay(folio))
		return;

	*skip = true;
	if (!sem)
		return;

	if (down_read_trylock(sem)) {
		*got_lock = true;
	} else {
		/* rmap trylock failed: skip the walk, reclaim it later */
		folio_set_skiped_lock(folio);
		*got_lock = false;
	}
}

static void get_folio_trylock_result(void *data, struct folio *folio,
				     bool *trylock_failed)
{
	folio_clear_nolockdelay(folio);

	if (unlikely(!READ_ONCE(async_shrink_lruvec_setup)) ||
	    unlikely(process_is_shrink_lruvecd(current)))
		return;

	if (folio_test_skiped_lock(folio))
		*trylock_failed = true;
}

static void folio_trylock_clear(void *data, struct folio *folio)
{
	folio_clear_nolockdelay(folio);
	folio_clear_skiped_lock(folio);
}

static int kshrink_lruvecd_status_show(struct seq_file *m, void *arg)
{
	seq_printf(m,
		   "kshrink_lruvecd_setup:     %s\n"
		   "shrink_lruvec_pages:     %lu\n"
		   "shrink_lruvec_handle_pages:     %lu\n"
		   "shrink_lruvec_pages_max:     %lu\n\n",
		   READ_ONCE(async_shrink_lruvec_setup) ? "enable" : "disable",
		   READ_ONCE(shrink_lruvec_pages),
		   READ_ONCE(shrink_lruvec_handle_pages),
		   READ_ONCE(shrink_lruvec_pages_max));
	return 0;
}

static void unregister_shrink_lruvecd_vendor_hooks(void)
{
	unregister_trace_android_vh_do_folio_trylock(do_folio_trylock, NULL);
	unregister_trace_android_vh_get_folio_trylock_result(get_folio_trylock_result, NULL);
	unregister_trace_android_vh_folio_trylock_clear(folio_trylock_clear, NULL);
	unregister_trace_android_vh_folio_trylock_set(folio_trylock_set, NULL);
	unregister_trace_android_vh_handle_trylock_failed_folio(handle_failed_folio_trylock, NULL);
}

static int register_shrink_lruvecd_vendor_hooks(void)
{
	int ret;

	ret = register_trace_android_vh_handle_trylock_failed_folio(handle_failed_folio_trylock, NULL);
	ret = ret ?: register_trace_android_vh_folio_trylock_set(folio_trylock_set, NULL);
	ret = ret ?: register_trace_android_vh_folio_trylock_clear(folio_trylock_clear, NULL);
	ret = ret ?: register_trace_android_vh_get_folio_trylock_result(get_folio_trylock_result, NULL);
	ret = ret ?: register_trace_android_vh_do_folio_trylock(do_folio_trylock, NULL);
	if (ret)
		unregister_shrink_lruvecd_vendor_hooks();
	return ret;
}

static int __init kshrink_lruvec_init(void)
{
	struct task_struct *tsk;
	int ret;

	tsk = kthread_run(shrink_lruvecd, NULL, "kshrink_lruvecd");
	if (IS_ERR(tsk)) {
		pr_err("failed to start kshrink_lruvecd: %ld\n", PTR_ERR(tsk));
		return PTR_ERR(tsk);
	}
	shrink_lruvec_tsk = tsk;

	ret = register_shrink_lruvecd_vendor_hooks();
	if (ret) {
		pr_err("failed to register vendor hooks: %d\n", ret);
		kthread_stop(tsk);
		shrink_lruvec_tsk = NULL;
		return ret;
	}

	proc_create_single("kshrink_lruvecd_status", 0444, NULL,
			   kshrink_lruvecd_status_show);
	WRITE_ONCE(async_shrink_lruvec_setup, true);

	pr_info("started\n");
	return 0;
}
late_initcall(kshrink_lruvec_init);

MODULE_DESCRIPTION("Asynchronous reclaim of rmap-contended folios");
MODULE_LICENSE("GPL v2");
