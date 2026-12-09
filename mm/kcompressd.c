// SPDX-License-Identifier: GPL-2.0
/*
 * Kcompressd: move zram compression out of kswapd.
 *
 * When kswapd writes an anon folio to a synchronous swap device (zram),
 * the compression runs inline and holds up page scanning. Kcompressd
 * takes those writes from a per-node FIFO and does them in its own thread.
 *
 * Based on "mm: Add Kcompressd for accelerated memory compression" by
 * Qun-Wei Lin and Barry Song, and on the KMI-safe layout of the Melt 5.10
 * port: all state lives here, outside struct pglist_data.
 */
#define pr_fmt(fmt) "kcompressd: " fmt

#include <linux/init.h>
#include <linux/kfifo.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/nodemask.h>
#include <linux/pagemap.h>
#include <linux/sched.h>
#include <linux/swap.h>
#include <linux/wait.h>
#include <linux/writeback.h>

#include "swap.h"

#define KCOMPRESS_FIFO_SIZE	256

struct kcompress {
	wait_queue_head_t wait;
	struct task_struct *task;
	DECLARE_KFIFO_PTR(fifo, struct folio *);
};

static struct kcompress kcompress_data[MAX_NUMNODES];

/*
 * Called from swap_writepage() with the folio locked and in the swap cache.
 * The swap cache keeps the folio alive and the lock keeps it there until
 * kcompressd has started the write, so no extra reference is needed.
 */
bool kcompressd_store(struct folio *folio)
{
	struct kcompress *kc = &kcompress_data[numa_node_id()];

	if (unlikely(!READ_ONCE(kc->task)))
		return false;
	if (!current_is_kswapd() || current == kc->task)
		return false;
	if (!folio_test_anon(folio))
		return false;
	if (!(data_race(swp_swap_info(folio->swap)->flags) & SWP_SYNCHRONOUS_IO))
		return false;

	/* kswapd is the only producer for its node */
	if (!kfifo_put(&kc->fifo, folio))
		return false;

	wake_up_interruptible(&kc->wait);
	return true;
}

static int kcompressd(void *p)
{
	struct kcompress *kc = p;
	struct folio *folio;
	struct writeback_control wbc = {
		.sync_mode = WB_SYNC_NONE,
		.nr_to_write = SWAP_CLUSTER_MAX,
		.range_start = 0,
		.range_end = LLONG_MAX,
		.for_reclaim = 1,
	};

	/* Behave like kswapd: may dip into reserves, never direct-reclaims. */
	current->flags |= PF_MEMALLOC | PF_KSWAPD;

	while (!kthread_should_stop()) {
		wait_event_interruptible(kc->wait,
					 !kfifo_is_empty(&kc->fifo) ||
					 kthread_should_stop());

		while (kfifo_get(&kc->fifo, &folio))
			__swap_writepage(&folio->page, &wbc);
	}

	current->flags &= ~(PF_MEMALLOC | PF_KSWAPD);
	return 0;
}

static int __init kcompressd_init(void)
{
	struct task_struct *tsk;
	int nid;

	for_each_node_state(nid, N_MEMORY) {
		struct kcompress *kc = &kcompress_data[nid];

		init_waitqueue_head(&kc->wait);
		if (kfifo_alloc(&kc->fifo, KCOMPRESS_FIFO_SIZE, GFP_KERNEL)) {
			pr_err("node %d: kfifo_alloc failed\n", nid);
			continue;
		}

		tsk = kthread_create_on_node(kcompressd, kc, nid,
					     "kcompressd%d", nid);
		if (IS_ERR(tsk)) {
			pr_err("node %d: failed to start: %ld\n", nid, PTR_ERR(tsk));
			kfifo_free(&kc->fifo);
			continue;
		}

		/* Publish the thread only once its FIFO is ready. */
		smp_store_release(&kc->task, tsk);
		wake_up_process(tsk);
	}

	return 0;
}
module_init(kcompressd_init);
