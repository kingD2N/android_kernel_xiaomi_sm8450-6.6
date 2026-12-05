// SPDX-License-Identifier: GPL-2.0
/*
 * kmsg66 - perekam log kernel ke partisi "oops" untuk debug bootloop ingres.
 *
 * ramoops di ingres tidak selamat lewat reboot, jadi log boot yang gagal hilang.
 * Driver ini menyalin isi log kernel (maks ~1 MB terbaru) ke partisi "oops"
 * setiap 500 ms selama 180 detik pertama setelah boot. Tiap boot memakai slot
 * berbeda (7 slot bergiliran), jadi log boot yang gagal tidak tertimpa oleh
 * boot recovery berikutnya.
 *
 * Tata letak (offset dari awal partisi "oops"):
 *   8 MB          : header penghitung "K66CNT <n>"
 *   9 MB + i*1 MB : slot i (4 KB header teks + log)
 *
 * Matikan lewat cmdline: kmsg66.mati=1
 */

#define pr_fmt(fmt) "kmsg66: " fmt

#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gfp.h>
#include <linux/init.h>
#include <linux/kmsg_dump.h>
#include <linux/kthread.h>
#include <linux/moduleparam.h>
#include <linux/string.h>
#include <linux/timekeeping.h>
#include <linux/utsname.h>

#define K66_PART	"oops"
#define K66_BASE	(8ULL << 20)
#define K66_SLOT_SZ	(1U << 20)
#define K66_SLOTS	7
#define K66_HDR_SZ	4096
#define K66_LOG_SZ	(K66_SLOT_SZ - K66_HDR_SZ)
#define K66_ORDER	8	/* 2^8 * 4 KB = 1 MB */
#define K66_INTERVAL_MS	500
#define K66_DURASI_MS	180000
#define K66_TUNGGU_MS	60000

static bool mati;
module_param(mati, bool, 0444);

static int k66_cocok(struct device *dev, const void *data)
{
	struct block_device *bdev = dev_to_bdev(dev);

	return bdev->bd_meta_info &&
	       !strcmp((const char *)bdev->bd_meta_info->volname, K66_PART);
}

static int k66_io(struct block_device *bdev, blk_opf_t op, u64 off,
		  struct page *page, unsigned int len)
{
	unsigned int n = DIV_ROUND_UP(len, PAGE_SIZE), i;
	struct bio *bio;
	int ret;

	bio = bio_alloc(bdev, n, op, GFP_KERNEL);
	if (!bio)
		return -ENOMEM;
	bio->bi_iter.bi_sector = off >> SECTOR_SHIFT;
	for (i = 0; i < n; i++) {
		if (bio_add_page(bio, nth_page(page, i), PAGE_SIZE, 0) != PAGE_SIZE) {
			bio_put(bio);
			return -EIO;
		}
	}
	ret = submit_bio_wait(bio);
	bio_put(bio);
	return ret;
}

static int k66_thread(void *unused)
{
	struct block_device *bdev = NULL;
	struct kmsg_dump_iter iter;
	struct device *dev = NULL;
	struct page *page;
	char *buf, *log;
	unsigned int boot = 0, slot, flush = 0;
	size_t len = 0;
	u64 slot_off, waktu;
	int ret;

	/* tunggu partisi "oops" muncul (UFS dimuat di init tahap 1) */
	while (ktime_get_boottime_ns() / NSEC_PER_MSEC < K66_TUNGGU_MS) {
		dev = class_find_device(&block_class, NULL, NULL, k66_cocok);
		if (dev)
			break;
		msleep(100);
	}
	if (!dev) {
		pr_err("partisi %s tidak ditemukan\n", K66_PART);
		return 0;
	}

	bdev = blkdev_get_by_dev(dev->devt, BLK_OPEN_READ | BLK_OPEN_WRITE,
				 NULL, NULL);
	put_device(dev);
	if (IS_ERR(bdev)) {
		pr_err("gagal membuka %s: %ld\n", K66_PART, PTR_ERR(bdev));
		return 0;
	}
	if (bdev_nr_bytes(bdev) < K66_BASE + K66_SLOT_SZ * (K66_SLOTS + 1)) {
		pr_err("partisi %s terlalu kecil\n", K66_PART);
		goto keluar;
	}

	page = alloc_pages(GFP_KERNEL | __GFP_ZERO, K66_ORDER);
	if (!page) {
		pr_err("gagal alokasi buffer\n");
		goto keluar;
	}
	buf = page_address(page);
	log = buf + K66_HDR_SZ;

	/* baca & naikkan penghitung boot */
	if (!k66_io(bdev, REQ_OP_READ, K66_BASE, page, PAGE_SIZE)) {
		buf[PAGE_SIZE - 1] = '\0';
		if (sscanf(buf, "K66CNT %u", &boot) != 1)
			boot = 0;
	}
	boot++;
	memset(buf, 0, PAGE_SIZE);
	scnprintf(buf, PAGE_SIZE, "K66CNT %u\n", boot);
	ret = k66_io(bdev, REQ_OP_WRITE | REQ_SYNC | REQ_FUA, K66_BASE, page,
		     PAGE_SIZE);
	if (ret) {
		pr_err("gagal menulis penghitung: %d\n", ret);
		goto bebas;
	}
	slot = boot % K66_SLOTS;
	slot_off = K66_BASE + (u64)K66_SLOT_SZ * (slot + 1);
	pr_info("aktif: boot=%u slot=%u\n", boot, slot);

	do {
		waktu = ktime_get_boottime_ns() / NSEC_PER_MSEC;
		memset(buf, 0, K66_SLOT_SZ);
		kmsg_dump_rewind(&iter);
		len = 0;
		kmsg_dump_get_buffer(&iter, true, log, K66_LOG_SZ, &len);
		flush++;
		scnprintf(buf, K66_HDR_SZ,
			  "K66LOG boot=%u slot=%u flush=%u uptime_ms=%llu len=%zu kernel=%s\n",
			  boot, slot, flush, waktu, len, init_utsname()->release);
		ret = k66_io(bdev, REQ_OP_WRITE | REQ_SYNC | REQ_FUA, slot_off,
			     page, K66_HDR_SZ + round_up(len, PAGE_SIZE));
		if (ret) {
			pr_err("gagal menulis log: %d\n", ret);
			break;
		}
		msleep(K66_INTERVAL_MS);
	} while (waktu < K66_DURASI_MS);

	pr_info("selesai: %u kali simpan\n", flush);
bebas:
	__free_pages(page, K66_ORDER);
keluar:
	blkdev_put(bdev, NULL);
	return 0;
}

static int __init kmsg66_init(void)
{
	struct task_struct *t;

	if (mati)
		return 0;
	t = kthread_run(k66_thread, NULL, "kmsg66");
	if (IS_ERR(t))
		pr_err("gagal membuat thread: %ld\n", PTR_ERR(t));
	return 0;
}
late_initcall(kmsg66_init);
