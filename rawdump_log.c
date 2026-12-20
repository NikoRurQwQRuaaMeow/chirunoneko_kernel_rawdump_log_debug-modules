// SPDX-License-Identifier: GPL-2.0
/*
 * rawdump_log: keep the kernel log across a reboot or a panic by writing it onto a raw partition.
 *
 * Originally written by Jiaqi as part of k618_probe (kernel-6.18/k618_probe.c in
 * https://github.com/JiaqiLi404/android_kernel_618_for_sm8550, commit
 * ab67928a076e8e362ce5941b0fcdd115a2f7870b), a bring-up debug module that also carried a partition
 * write guard, DRM debugging, syscall watches and more. Log-only extraction by NikoRurQwQRuaaMeow:
 * only the log writer is left here.
 *
 * Two channels go onto the partition named by log_part, laid out from log_offset_kb:
 *
 *   slot 0, slot 1  (log_slot_kb each)  whole copies of the log, alternating (K618LOG ... K618END)
 *   slot 2          (log_slot_kb)       one extra copy made by the stall watch
 *   ring            (log_ring_kb)       the log written forward in 4 KB blocks (K618RNG ... K618END);
 *                                       the first log_ring_keep_kb are written once, the rest wraps
 *
 * The magic strings K618LOG / K618RNG / K618END are kept from k618_probe on purpose: the on-disk
 * format is byte-identical, so the original reader (k618_rdread.py, here tools/rawdump_read.py)
 * still parses it. Do not change them.
 *
 * Safety: nothing is written unless log_part (or log_path, a file) is set. A block device is only
 * written when the partition table's own name for it (its volname) is log_part, also when it was
 * opened by log_major/log_minor. On Xiaomi SM8550 phones "rawdump" is a scratch partition for the
 * ROM's own crash dumps and is safe to overwrite; on any other device pick a partition that is
 * really unused, never userdata or anything the system mounts.
 */
#include <linux/blkdev.h>
#include <linux/delay.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/kdebug.h>
#include <linux/kernel.h>
#include <linux/kmsg_dump.h>
#include <linux/kthread.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/panic_notifier.h>
#include <linux/proc_fs.h>
#include <linux/random.h>
#include <linux/sched.h>
#include <linux/sched/clock.h>
#include <linux/sched/debug.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/seq_file.h>
#include <linux/stacktrace.h>
#include <linux/string.h>
#include <linux/uio.h>
#include <linux/utsname.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <net/net_namespace.h>

/* a write to a block device has to be a whole number of blocks, and 4 KB covers UFS */
#define BLK 4096
/* room kept at the front of the buffer for the copy's own header line */
#define HEAD 160

/* the partition to write to, by its name in the partition table. Empty: do nothing at all. */
static char *log_part = "";
module_param(log_part, charp, 0444);
/* log_path= writes to a file instead of /dev/block/by-name/<log_part> (to try this out in QEMU) */
static char *log_path = "";
module_param(log_path, charp, 0444);
/*
 * log_major/log_minor= take the partition by its device numbers instead of its by-name link, which
 * first-stage init only makes once it walks the block uevents, well after the disk itself appears.
 * The partition's own name still has to be log_part, so the numbers cannot send a write elsewhere.
 */
static unsigned int log_major, log_minor;
module_param(log_major, uint, 0444);
module_param(log_minor, uint, 0444);
/* a partition whose by-name link leads to the disk that log_part is on (init mounts this one) */
static char *log_from = "metadata";
module_param(log_from, charp, 0444);
/*
 * The first write at log_start_ms, then one every log_every_ms (0: only one). Until the partition is
 * there -- the disk takes a second or two to show up -- it is tried again every log_poll_ms. What it
 * writes then is the newest log_buf_kb of the log, into one of two slots of log_slot_kb from
 * log_offset_kb into the partition.
 */
static unsigned int log_start_ms = 1500;
module_param(log_start_ms, uint, 0444);
static unsigned int log_poll_ms = 200;
module_param(log_poll_ms, uint, 0444);
static unsigned int log_every_ms;
module_param(log_every_ms, uint, 0444);
static unsigned int log_offset_kb;
module_param(log_offset_kb, uint, 0444);
static unsigned int log_slot_kb = 2048;
module_param(log_slot_kb, uint, 0444);
static unsigned int log_buf_kb = 1024;
module_param(log_buf_kb, uint, 0444);

static struct file *log_file;
static unsigned int log_seq;
static char *log_text;
/* the writer's whereabouts for the stall watch: its pid, its step, when it last finished a copy */
static pid_t log_worker;
static unsigned int log_phase;
static unsigned long log_done_at;

static void log_name(char *path, size_t size)
{
	if (*log_path)
		strscpy(path, log_path, size);
	else if (log_major)
		snprintf(path, size, "%u:%u", log_major, log_minor);
	else
		snprintf(path, size, "/dev/block/by-name/%s", log_part);
}

/* the partition table's own name for a partition ("" for a whole disk) */
static const char *part_name(struct block_device *bdev)
{
	return bdev->bd_meta_info ? (const char *)bdev->bd_meta_info->volname : "";
}

/*
 * The partition by the name in the partition table, since first-stage init only makes by-name links
 * for the partitions it mounts itself. It asks the disk that holds log_from (which init does link,
 * because it mounts it) for the partition named log_part: device numbers alone would not do it --
 * a disk's 16th and later partitions take numbers from the extended major's one pool, which all the
 * disks share in whatever order they are scanned.
 */
static dev_t part_on(struct file *disk)
{
	struct block_device *part;
	unsigned long i;

	xa_for_each(&file_bdev(disk)->bd_disk->part_tbl, i, part)
		if (!strcmp(part_name(part), log_part))
			return part->bd_dev;
	return 0;
}

/* whole disk n (sda.., or vda.. under QEMU), read-only, by the numbers sysfs gives for it */
static struct file *open_disk(unsigned int n)
{
	char path[32], num[16];
	unsigned int maj, mi;
	struct file *f;
	loff_t pos = 0;
	ssize_t r;

	snprintf(path, sizeof(path), "/sys/block/%s%c/dev", n < 16 ? "sd" : "vd", 'a' + n % 16);
	f = filp_open(path, O_RDONLY, 0);
	if (IS_ERR(f))
		return NULL;
	r = kernel_read(f, num, sizeof(num) - 1, &pos);
	filp_close(f, NULL);
	if (r <= 0)
		return NULL;
	num[r] = '\0';
	if (sscanf(num, "%u:%u", &maj, &mi) != 2)
		return NULL;
	f = bdev_file_open_by_dev(MKDEV(maj, mi), BLK_OPEN_READ, NULL, NULL);
	return IS_ERR(f) ? NULL : f;
}

/* only a partition whose own name is log_part can come out of here */
static struct file *find_part(void)
{
	char path[80];
	struct file *f;
	unsigned int n;
	dev_t dev = 0;

	snprintf(path, sizeof(path), "/dev/block/by-name/%s", log_from);
	f = bdev_file_open_by_path(path, BLK_OPEN_READ, NULL, NULL);
	if (!IS_ERR(f)) {
		dev = part_on(f);
		fput(f);
		if (!dev)
			pr_emerg("rawdump_log: no partition '%s' on the disk of '%s'\n", log_part, log_from);
	} else {
		/* a disk that is there but not scanned yet has no partitions: the next try sees them */
		for (n = 0; n < 32 && !dev; n++) {
			f = open_disk(n);
			if (f) {
				dev = part_on(f);
				fput(f);
			}
		}
	}
	if (!dev)
		return NULL;
	pr_emerg("rawdump_log: '%s' is %u:%u\n", log_part, MAJOR(dev), MINOR(dev));
	f = bdev_file_open_by_dev(dev, BLK_OPEN_WRITE, NULL, NULL);
	return IS_ERR(f) ? NULL : f;
}

/*
 * The partition (or file) to write to, opened once and then kept open. Its by-name link only exists
 * once first-stage init has walked the block uevents, which it does after loading us, so the first
 * attempts can fail and are simply tried again. A partition is written to only when the partition
 * table's own name for it is the one that was asked for.
 */
static struct file *open_log_dev(void)
{
	static unsigned int tries;
	struct block_device *bdev;
	const char *name;
	char path[80];
	struct file *f;

	log_name(path, sizeof(path));
	if (*log_path) {
		f = filp_open(path, O_WRONLY | O_CREAT | O_LARGEFILE, 0600);
		if (IS_ERR(f))
			return NULL;
		/*
		 * Before init mounts it, a path like /metadata is only a directory of the ramdisk,
		 * and a file written there is lost with the RAM. Wait for a file system that has a
		 * disk under it, and look again later.
		 */
		if (!file_inode(f)->i_sb->s_bdev) {
			pr_emerg("rawdump_log: %s is not on a disk yet (%s)\n", path,
				 file_inode(f)->i_sb->s_type->name);
			fput(f);
			return NULL;
		}
		pr_emerg("rawdump_log: writing the log to %s on %s\n", path,
			 file_inode(f)->i_sb->s_id);
		return f;
	}
	if (log_major) {
		f = bdev_file_open_by_dev(MKDEV(log_major, log_minor), BLK_OPEN_WRITE, NULL, NULL);
	} else {
		f = bdev_file_open_by_path(path, BLK_OPEN_WRITE, NULL, NULL);
		/* no by-name link of its own (init only links what it mounts): ask its disk */
		if (IS_ERR(f)) {
			f = find_part();
			if (f)
				return f;
			f = ERR_PTR(-ENODEV);
		}
	}
	if (IS_ERR(f)) {
		/* the first tries can be too early for the disk: say so a few times, then keep trying */
		if (tries++ < 3)
			pr_emerg("rawdump_log: no '%s' yet (%s: %ld)\n", log_part, path, PTR_ERR(f));
		return NULL;
	}
	bdev = file_bdev(f);
	name = part_name(bdev);
	if (!*log_part || strcmp(name, log_part)) {
		pr_emerg("rawdump_log: %s is '%s', not the partition '%s'\n", path, name, log_part);
		fput(f);
		return NULL;
	}
	pr_emerg("rawdump_log: writing the log to %s (%s)\n", path, name);
	return f;
}

/*
 * One whole copy of the log: "K618LOG seq <n> <release> at <ms> ms\n", the newest log_buf_kb of the
 * log, "K618END\n", zeros up to the next 4 KB. Copies go into the two slots in turn, so a write that
 * is cut short cannot take the last good one with it.
 */
static size_t log_fill(char *text, unsigned int seq, size_t *len)
{
	struct kmsg_dump_iter iter;
	int n;

	*len = 0;
	n = snprintf(text, HEAD, "K618LOG seq %u %s at %llu ms\n", seq, init_utsname()->release,
		     div_u64(local_clock(), NSEC_PER_MSEC));
	/* the newest part of the log, so that a slot too small loses the start and not the end */
	kmsg_dump_rewind(&iter);
	kmsg_dump_get_buffer(&iter, true, text + n, (size_t)log_buf_kb * 1024 - n - 8 - BLK, len);
	memcpy(text + n + *len, "K618END\n", 8);
	memset(text + n + *len + 8, 0, ALIGN(n + *len + 8, BLK) - (n + *len + 8));
	return ALIGN(n + *len + 8, BLK);
}

static void write_log(void)
{
	size_t len, total;
	loff_t pos;
	ssize_t w;

	if (!log_file)
		log_file = open_log_dev();
	if (!log_file || !log_text)
		return;
	/* where the writer is, for the stall watch (log_stall_ms) */
	WRITE_ONCE(log_worker, task_pid_nr(current));
	WRITE_ONCE(log_phase, 1);
	log_seq++;
	pos = ((loff_t)log_offset_kb + (loff_t)(log_seq & 1) * log_slot_kb) * 1024;
	total = log_fill(log_text, log_seq, &len);
	WRITE_ONCE(log_phase, 2);
	w = __kernel_write(log_file, log_text, total, &pos);
	if (w != (ssize_t)total) {
		/* said out loud: the copies after this one can carry it, if any get through */
		pr_emerg("rawdump_log: log seq %u FAILED: wrote %zd of %zu\n", log_seq, w, total);
		goto out;
	}
	WRITE_ONCE(log_phase, 3);
	vfs_fsync(log_file, 1);
	WRITE_ONCE(log_done_at, jiffies);
out:
	WRITE_ONCE(log_phase, 0);
	pr_emerg("rawdump_log: log seq %u: %zu bytes of log, to %llu\n", log_seq, len, pos);
}

static void rawdump_log_work(struct work_struct *w);
static DECLARE_DELAYED_WORK(rawdump_log_dw, rawdump_log_work);

static void rawdump_log_work(struct work_struct *w)
{
	write_log();
	/* not open yet: try again soon; open: the next copy, if periodic copies were asked for */
	if (!log_file)
		queue_delayed_work(system_unbound_wq, &rawdump_log_dw, msecs_to_jiffies(log_poll_ms));
	else if (log_every_ms)
		queue_delayed_work(system_unbound_wq, &rawdump_log_dw, msecs_to_jiffies(log_every_ms));
}

/*
 * The stall watch: when no copy has finished for log_stall_ms (only with log_every_ms set), say
 * where the writer is stuck, dump the stacks of the tasks in uninterruptible sleep, and write one
 * copy into the third slot through a handle of its own.
 */
static unsigned int log_stall_ms = 1500;
module_param(log_stall_ms, uint, 0444);
static const char * const log_phase_name[] = { "idle", "reading the log", "writing", "flushing" };
static struct task_struct *log_wd;
static char *log_text2;

/*
 * O_DIRECT | O_DSYNC on a handle we already hold: the flags a write really goes by are the cached
 * f_iocb_flags, set when the file was opened, so changing f_flags alone does nothing -- the writes
 * would stay buffered and reach the disk only when something else flushes the device. A panic's
 * blocks must not depend on that.
 */
static void log_make_direct(struct file *f)
{
	f->f_flags |= O_DIRECT | O_DSYNC;
	f->f_iocb_flags = iocb_flags(f);
}

/* a task found under rcu may be on its way out; its reference count says so */
static bool get_task_struct_safe(struct task_struct *t)
{
	return refcount_inc_not_zero(&t->usage);
}

static void log_stall_stacks(pid_t writer)
{
	struct task_struct *g, *t, *task[16];
	unsigned long ents[24];
	unsigned int n = 0, i, j, nr, st;

	rcu_read_lock();
	for_each_process_thread(g, t) {
		if (n >= ARRAY_SIZE(task))
			goto taken;
		st = READ_ONCE(t->__state);
		/* idle kernel threads sleep as TASK_IDLE (uninterruptible + no load): not waiters */
		if (task_pid_nr(t) != writer &&
		    (!(st & TASK_UNINTERRUPTIBLE) || (st & TASK_NOLOAD)))
			continue;
		if (!get_task_struct_safe(t))
			continue;
		task[n++] = t;
	}
taken:
	rcu_read_unlock();
	for (j = 0; j < n; j++) {
		t = task[j];
		nr = stack_trace_save_tsk(t, ents, ARRAY_SIZE(ents), 0);
		pr_emerg("rawdump_stall: %s[%d]%s state %u, %u frames\n", t->comm, task_pid_nr(t),
			 task_pid_nr(t) == writer ? " (the writer)" : "", READ_ONCE(t->__state), nr);
		for (i = 0; i < nr; i++)
			pr_emerg("rawdump_stall:   %pS\n", (void *)ents[i]);
		put_task_struct(t);
	}
}

static void log_stall_copy(void)
{
	size_t len, total;
	struct file *f;
	loff_t pos;
	ssize_t w;

	if (!log_text2 || !log_file)
		return;
	if (*log_path) {
		/* a file (the QEMU check): the same handle */
		f = get_file(log_file);
	} else {
		/* the same partition as log_file, which already passed the name check */
		f = bdev_file_open_by_dev(file_bdev(log_file)->bd_dev, BLK_OPEN_WRITE, NULL, NULL);
		if (IS_ERR(f)) {
			pr_emerg("rawdump_stall: no second handle: %ld\n", PTR_ERR(f));
			return;
		}
		log_make_direct(f);
	}
	total = log_fill(log_text2, log_seq + 1, &len);
	pos = ((loff_t)log_offset_kb + 2 * (loff_t)log_slot_kb) * 1024;
	w = __kernel_write(f, log_text2, total, &pos);
	pr_emerg("rawdump_stall: copy into the third slot: wrote %zd of %zu\n", w, total);
	fput(f);
}

static int log_wd_fn(void *unused)
{
	bool told = false;

	/* real time, so that ordinary work being starved is something it can still report */
	sched_set_fifo_low(current);
	while (!kthread_should_stop()) {
		unsigned long done;
		unsigned int ms;

		schedule_timeout_idle(msecs_to_jiffies(500));
		done = READ_ONCE(log_done_at);
		if (!log_file || !done)
			continue;
		ms = jiffies_to_msecs(jiffies - done);
		if (ms < log_stall_ms) {
			told = false;
			continue;
		}
		if (told)
			continue;
		told = true;
		pr_emerg("rawdump_stall: no copy for %u ms; the writer is %s (seq %u, pid %d)\n", ms,
			 log_phase_name[READ_ONCE(log_phase) & 3], log_seq, READ_ONCE(log_worker));
		log_stall_stacks(READ_ONCE(log_worker));
		log_stall_copy();
	}
	return 0;
}

/*
 * The ring: printk records written forward, a 4 KB block at a time, every log_ring_ms, through an
 * O_DIRECT | O_DSYNC handle, so a block that was written is on the disk. It starts after the three
 * slots; the first log_ring_keep_kb (at most half the ring) keep the start of the boot, the rest
 * wraps. Each block: "K618RNG <idx> at <ms> ms, <bytes> bytes, run <hex>\n" padded with newlines to
 * 96 bytes, the records, "K618END\n", zeros.
 */
static unsigned int log_ring_kb = 16384;
module_param(log_ring_kb, uint, 0444);
static unsigned int log_ring_ms = 20;
module_param(log_ring_ms, uint, 0444);
/* blocks one tick may write: early boot makes ~150 KB/s of log, in bursts */
static unsigned int log_ring_batch = 24;
module_param(log_ring_batch, uint, 0444);
static unsigned int log_ring_keep_kb = 32768;
module_param(log_ring_keep_kb, uint, 0444);
/* comma-separated texts: records holding one of them are left out of the ring (not the copies) */
static char *log_ring_skip = "";
module_param(log_ring_skip, charp, 0444);
/* how many blocks the panic notifier may write at most */
static unsigned int log_panic_blocks = 4096;
module_param(log_panic_blocks, uint, 0444);

#define RING_HEAD 96
#define SKIP_MAX 8
static struct task_struct *log_ring_task;
static char *log_ring_buf;		/* one page: a direct write wants a block-aligned buffer */
static struct file *log_ring_file;	/* O_DIRECT | O_DSYNC: a write of its own needs no flush */
static struct kmsg_dump_iter log_ring_iter;
/* where log_ring_iter stood after the last block that reached the disk */
static struct kmsg_dump_iter log_ring_done;
static unsigned int log_ring_idx, log_ring_blocks, log_ring_keep, log_ring_err;
static u32 log_ring_run;
static char skip_pat[SKIP_MAX][40];
static unsigned int skip_n, skip_count[SKIP_MAX];

/* where block idx goes: the kept part once, the rest of the ring in turn */
static loff_t log_ring_pos(unsigned int idx)
{
	unsigned int at = idx;

	if (idx >= log_ring_keep)
		at = log_ring_keep + (idx - log_ring_keep) % (log_ring_blocks - log_ring_keep);
	return ((loff_t)log_offset_kb + 3 * (loff_t)log_slot_kb) * 1024 + (loff_t)at * BLK;
}

static void log_skip_parse(void)
{
	const char *p = log_ring_skip;

	while (*p && skip_n < SKIP_MAX) {
		size_t l = strcspn(p, ",");

		if (l && l < sizeof(skip_pat[0]))
			memcpy(skip_pat[skip_n++], p, l);
		p += l;
		if (*p == ',')
			p++;
	}
}

static bool log_skip(const char *line, size_t len)
{
	unsigned int i;

	for (i = 0; i < skip_n; i++) {
		if (strnstr(line, skip_pat[i], len)) {
			skip_count[i]++;
			return true;
		}
	}
	return false;
}

/* once a minute at most, and only when something more was left out */
static void log_skip_report(void)
{
	static unsigned long next;
	static unsigned int told;
	unsigned int i, total = 0;
	char line[320];
	int n = 0;

	for (i = 0; i < skip_n; i++)
		total += skip_count[i];
	if (total == told || (next && time_before(jiffies, next)))
		return;
	told = total;
	next = jiffies + 60 * HZ;
	for (i = 0; i < skip_n; i++)
		n += scnprintf(line + n, sizeof(line) - n, "%s %u '%s'", i ? "," : "", skip_count[i],
			       skip_pat[i]);
	pr_info("rawdump_log: left out of the ring so far:%s\n", line);
}

/* /proc/net/rawdump_log reads the ring back through a read-only handle of its own */
static struct file *log_view_file;

/* the direct handle, onto the same partition the copies have already opened (and name-checked) */
static void log_ring_open(void)
{
	struct file *f, *v;
	char path[80];

	if (log_ring_file || !log_file || !log_ring_buf)
		return;
	if (*log_path)
		f = get_file(log_file);		/* a file (the QEMU check): the same handle */
	else
		f = bdev_file_open_by_dev(file_bdev(log_file)->bd_dev, BLK_OPEN_WRITE, NULL, NULL);
	if (IS_ERR(f)) {
		pr_emerg("rawdump_log: log ring has no handle: %ld\n", PTR_ERR(f));
		log_ring_err++;
		return;
	}
	log_make_direct(f);
	log_ring_blocks = max(1u, (unsigned int)(log_ring_kb * 1024 / BLK));
	log_ring_keep = min(log_ring_keep_kb * 1024 / BLK, log_ring_blocks / 2);
	log_skip_parse();
	log_ring_run = get_random_u32();
	kmsg_dump_rewind(&log_ring_iter);
	log_ring_done = log_ring_iter;
	log_ring_file = f;
	/* and one to read it back with, for /proc/net/rawdump_log */
	if (*log_path) {
		log_name(path, sizeof(path));
		v = filp_open(path, O_RDONLY | O_LARGEFILE, 0);
	} else {
		v = bdev_file_open_by_dev(file_bdev(log_file)->bd_dev, BLK_OPEN_READ, NULL, NULL);
		if (!IS_ERR(v))
			log_make_direct(v);
	}
	if (!IS_ERR(v))
		WRITE_ONCE(log_view_file, v);
	pr_emerg("rawdump_log: log ring on: %u blocks at +%u KB (the first %u kept), every %u ms, %u a tick, run %08x; %u texts left out; read-back %s\n",
		 log_ring_blocks, log_offset_kb + 3 * log_slot_kb, log_ring_keep, log_ring_ms,
		 log_ring_batch, log_ring_run, skip_n, IS_ERR(v) ? "none" : "on");
}

/*
 * At most max blocks of whatever printk has written since the last call. Each block says its own
 * index, so the reader can order them after the ring has wrapped. Returns how many were written.
 */
static unsigned int log_ring_drain(unsigned int max)
{
	unsigned int done = 0;
	loff_t pos;

	if (!log_ring_file)
		return 0;
	while (done < max) {
		struct kmsg_dump_iter from = log_ring_iter;
		size_t room = BLK - RING_HEAD - 8, used = 0, len;
		char *text = log_ring_buf + RING_HEAD;
		int n;

		/* whole records: one that would not fit waits for the next block */
		while (room - used >= 256 &&
		       kmsg_dump_get_line(&log_ring_iter, true, text + used, room - used, &len)) {
			if (!log_skip(text + used, len))
				used += len;
		}
		if (!used)
			break;
		n = snprintf(log_ring_buf, RING_HEAD, "K618RNG %u at %llu ms, %zu bytes, run %08x\n",
			     log_ring_idx, div_u64(local_clock(), NSEC_PER_MSEC), used, log_ring_run);
		n = min(n, RING_HEAD - 1);
		memset(log_ring_buf + n, '\n', RING_HEAD - n);
		memcpy(text + used, "K618END\n", 8);
		memset(text + used + 8, 0, room - used);
		pos = log_ring_pos(log_ring_idx);
		if (__kernel_write(log_ring_file, log_ring_buf, BLK, &pos) != BLK) {
			/* not on the disk: the same records go into the next try */
			log_ring_iter = from;
			log_ring_err++;
			break;
		}
		log_ring_done = log_ring_iter;
		log_ring_idx++;
		done++;
	}
	return done;
}

static int log_ring_fn(void *unused)
{
	/* the lowest real-time priority: above every ordinary thread */
	sched_set_fifo_low(current);
	while (!kthread_should_stop()) {
		schedule_timeout_idle(msecs_to_jiffies(log_ring_ms));
		log_ring_open();
		log_ring_drain(log_ring_batch);
		log_skip_report();
	}
	return 0;
}

/*
 * /proc/net/rawdump_log: the ring read back from the disk as plain text, for an adb shell without
 * root. /proc/net because of Android's policy: a module's own file elsewhere in /proc or /sys gets
 * the generic proc or sysfs label, which shell may not read, while one under /proc/net gets proc_net,
 * which shell reads. This run's blocks only, in index order, as they were when the file was opened.
 * (__kernel_read is not exported, so its body is here.)
 */
struct log_view {
	char *blk;		/* a page: a direct read wants an aligned buffer */
	unsigned int end;	/* blocks written when the file was opened */
	unsigned int kept;	/* of those, the ones in the kept part */
	unsigned int lo;	/* the oldest index the wrapping part still holds */
	unsigned int at;	/* the record show() is on: 0 the header, then blocks and the gap */
};

static unsigned int log_view_records(const struct log_view *v)
{
	return 1 + v->kept + (v->lo > v->kept) + (v->end - v->lo);
}

static ssize_t log_view_read(char *blk, unsigned int idx)
{
	struct kvec iov = { .iov_base = blk, .iov_len = BLK };
	struct file *f = READ_ONCE(log_view_file);
	struct iov_iter iter;
	struct kiocb kiocb;

	if (!f)
		return -ENODEV;
	init_sync_kiocb(&kiocb, f);
	kiocb.ki_pos = log_ring_pos(idx);
	iov_iter_kvec(&iter, ITER_DEST, &iov, 1, BLK);
	return f->f_op->read_iter(&kiocb, &iter);
}

static int log_view_show(struct seq_file *m, void *p)
{
	struct log_view *v = p;
	unsigned int r = v->at, idx, got, run;
	unsigned long long ms;
	size_t len;
	ssize_t n;

	if (!r) {
		seq_printf(m, "rawdump_log: run %08x, %u blocks written: %u kept from the start, %u overwritten, %u after them; %u write errors\n",
			   log_ring_run, v->end, v->kept, v->lo - v->kept, v->end - v->lo, log_ring_err);
		return 0;
	}
	r--;
	if (r < v->kept) {
		idx = r;
	} else if (v->lo > v->kept && r == v->kept) {
		seq_printf(m, "\n[rawdump_log: blocks %u..%u were overwritten]\n\n", v->kept, v->lo - 1);
		return 0;
	} else {
		idx = v->lo + (r - v->kept - (v->lo > v->kept));
	}
	n = log_view_read(v->blk, idx);
	if (n != BLK) {
		seq_printf(m, "\n[rawdump_log: block %u could not be read: %zd]\n", idx, n);
		return 0;
	}
	if (sscanf(v->blk, "K618RNG %u at %llu ms, %zu bytes, run %x", &got, &ms, &len, &run) != 4 ||
	    got != idx || run != log_ring_run || len > BLK - RING_HEAD - 8) {
		seq_printf(m, "\n[rawdump_log: block %u was rewritten during this read]\n", idx);
		return 0;
	}
	seq_write(m, v->blk + RING_HEAD, len);
	return 0;
}

static void *log_view_start(struct seq_file *m, loff_t *pos)
{
	struct log_view *v = m->private;

	if (*pos >= log_view_records(v))
		return NULL;
	v->at = *pos;
	return v;
}

static void *log_view_next(struct seq_file *m, void *p, loff_t *pos)
{
	++*pos;
	return log_view_start(m, pos);
}

static void log_view_stop(struct seq_file *m, void *p)
{
}

static const struct seq_operations log_view_seq = {
	.start = log_view_start,
	.next = log_view_next,
	.stop = log_view_stop,
	.show = log_view_show,
};

static int log_view_open(struct inode *inode, struct file *file)
{
	struct log_view *v = __seq_open_private(file, &log_view_seq, sizeof(*v));
	unsigned int wrap;

	if (!v)
		return -ENOMEM;
	v->blk = (char *)__get_free_page(GFP_KERNEL);
	if (!v->blk) {
		seq_release_private(inode, file);
		return -ENOMEM;
	}
	v->end = READ_ONCE(log_ring_idx);
	wrap = log_ring_blocks - log_ring_keep;
	v->kept = min(v->end, log_ring_keep);
	v->lo = v->end - v->kept > wrap ? v->end - wrap : v->kept;
	return 0;
}

static int log_view_release(struct inode *inode, struct file *file)
{
	struct log_view *v = ((struct seq_file *)file->private_data)->private;

	free_page((unsigned long)v->blk);
	return seq_release_private(inode, file);
}

static const struct proc_ops log_view_ops = {
	.proc_open = log_view_open,
	.proc_read_iter = seq_read_iter,
	.proc_lseek = seq_lseek,
	.proc_release = log_view_release,
};
static bool log_view_on;

/*
 * A panic stops the other CPUs and never schedules again, so nothing of ours runs after it: the
 * notifier itself has to write. Interrupts come back on for the write (the disk's completion
 * interrupt on this CPU is what it waits for) and go off again afterwards, and the number of blocks
 * is bounded, so a disk that no longer answers cannot make this worse than it already is. An oops
 * in task context is left to the ring's thread (rawdump_die_event); one in interrupt context waits
 * here a little for that thread.
 */
static atomic_t log_panic_busy = ATOMIC_INIT(0);
static unsigned int log_panic_runs;

static void log_panic_drain(const char *why, struct pt_regs *regs)
{
	unsigned long flags;
	unsigned int n, i, from;

	if (!log_ring_file || log_panic_runs >= 3 || atomic_cmpxchg(&log_panic_busy, 0, 1))
		return;
	log_panic_runs++;
	if (in_interrupt()) {
		pr_emerg("rawdump_log: %s in interrupt context: the ring's thread writes it\n", why);
		if (regs)
			show_regs(regs);
		from = READ_ONCE(log_ring_idx);
		if (log_ring_task)
			wake_up_process(log_ring_task);
		for (i = 0; i < 300; i++) {
			mdelay(1);
			if (i >= 60 && READ_ONCE(log_ring_idx) > from + 1)
				break;
		}
		atomic_set(&log_panic_busy, 0);
		return;
	}
	pr_emerg("rawdump_log: %s: writing the rest of the log (%u blocks so far, %u errors)\n", why,
		 log_ring_idx, log_ring_err);
	/* the ring's thread may have been stopped halfway through a block: start from the last good one */
	log_ring_iter = log_ring_done;
	local_irq_save(flags);
	local_irq_enable();
	n = log_ring_drain(log_panic_blocks);
	local_irq_restore(flags);
	pr_emerg("rawdump_log: %s: %u blocks written\n", why, n);
	atomic_set(&log_panic_busy, 0);
}

static int rawdump_panic_event(struct notifier_block *nb, unsigned long ev, void *p)
{
	log_panic_drain("panic", NULL);
	return NOTIFY_DONE;
}

static int rawdump_die_event(struct notifier_block *nb, unsigned long ev, void *p)
{
	struct die_args *args = p;

	if (ev != DIE_OOPS)
		return NOTIFY_DONE;
	if (in_interrupt()) {
		log_panic_drain("oops", args ? args->regs : NULL);
		return NOTIFY_DONE;
	}
	/* task context: the ring's thread still runs and picks the oops up on its next tick */
	pr_emerg("rawdump_log: oops in task context: the ring's thread writes it\n");
	if (log_ring_task)
		wake_up_process(log_ring_task);
	return NOTIFY_DONE;
}

/* early in the chain, before notifiers that wait or reset the machine */
static struct notifier_block rawdump_panic_nb = {
	.notifier_call = rawdump_panic_event,
	.priority = 100,
};
static struct notifier_block rawdump_die_nb = {
	.notifier_call = rawdump_die_event,
	.priority = 100,
};
static bool panic_nb_on, die_nb_on;

/* ms until a time since boot, 0 if it has gone by */
static unsigned long delay_until(unsigned int ms)
{
	u64 now = div_u64(local_clock(), NSEC_PER_MSEC);

	return msecs_to_jiffies(ms > now ? ms - now : 0);
}

static int __init rawdump_log_init(void)
{
	if (!*log_part && !*log_path) {
		pr_info("rawdump_log: no log_part or log_path given: doing nothing\n");
		return 0;
	}
	/* a copy needs room for its header, a block of slack and its end mark, and has to fit a slot */
	if (log_buf_kb < 8 || log_buf_kb > log_slot_kb) {
		pr_err("rawdump_log: log_buf_kb %u must be at least 8 and at most log_slot_kb %u\n",
		       log_buf_kb, log_slot_kb);
		return -EINVAL;
	}
	pr_info("rawdump_log: log '%s%s' from %u ms every %u ms (poll %u), %u KB slots at +%u KB\n",
		log_part, log_path, log_start_ms, log_every_ms, log_poll_ms, log_slot_kb,
		log_offset_kb);
	/* the buffer for the log comes now, while asking for memory is still safe */
	log_text = vmalloc((size_t)log_buf_kb * 1024);
	if (!log_text)
		return -ENOMEM;
	queue_delayed_work(system_unbound_wq, &rawdump_log_dw, delay_until(log_start_ms));
	if (log_ring_kb && log_ring_ms) {
		/* a page, not vmalloc: a direct write takes the page behind the address */
		log_ring_buf = (char *)__get_free_page(GFP_KERNEL);
		log_ring_task = log_ring_buf ? kthread_run(log_ring_fn, NULL, "rawdump_ring") : NULL;
		if (IS_ERR(log_ring_task))
			log_ring_task = NULL;
		if (log_ring_task) {
			panic_nb_on = !atomic_notifier_chain_register(&panic_notifier_list,
								     &rawdump_panic_nb);
			die_nb_on = !register_die_notifier(&rawdump_die_nb);
			/* the ring read back as text, for a shell without root */
			log_view_on = !!proc_create("rawdump_log", 0444, init_net.proc_net,
						    &log_view_ops);
		}
		pr_emerg("rawdump_log: log ring %s (%u KB), panic dump %s, oops dump %s, /proc/net/rawdump_log %s\n",
			 log_ring_task ? "asked for" : "NOT on", log_ring_kb,
			 panic_nb_on ? "on" : "NOT on", die_nb_on ? "on" : "NOT on",
			 log_view_on ? "on" : "NOT on");
	}
	if (log_stall_ms && log_every_ms) {
		log_text2 = vmalloc((size_t)log_buf_kb * 1024);
		log_wd = log_text2 ? kthread_run(log_wd_fn, NULL, "rawdump_wd") : NULL;
		if (IS_ERR(log_wd))
			log_wd = NULL;
		pr_emerg("rawdump_log: stall watch %s (%u ms)\n", log_wd ? "on" : "NOT on",
			 log_stall_ms);
	}
	return 0;
}
module_init(rawdump_log_init);

static void __exit rawdump_log_exit(void)
{
	if (panic_nb_on)
		atomic_notifier_chain_unregister(&panic_notifier_list, &rawdump_panic_nb);
	if (die_nb_on)
		unregister_die_notifier(&rawdump_die_nb);
	if (log_view_on)
		remove_proc_entry("rawdump_log", init_net.proc_net);
	if (log_ring_task)
		kthread_stop(log_ring_task);
	if (log_view_file)
		fput(log_view_file);
	if (log_ring_file)
		fput(log_ring_file);
	if (log_ring_buf)
		free_page((unsigned long)log_ring_buf);
	if (log_wd)
		kthread_stop(log_wd);
	cancel_delayed_work_sync(&rawdump_log_dw);
	if (log_file)
		fput(log_file);
	vfree(log_text);
	vfree(log_text2);
}
module_exit(rawdump_log_exit);

MODULE_DESCRIPTION("Kernel log recorder onto a raw partition: periodic copies and a ring flushed on panic");
MODULE_AUTHOR("Jiaqi (k618_probe)");
MODULE_AUTHOR("NikoRurQwQRuaaMeow <nikorur666mc@gmail.com> (log-only extraction)");
/* 6.18 exports the VFS's own calls into a namespace a module has to name */
MODULE_IMPORT_NS("ANDROID_GKI_VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver");
MODULE_LICENSE("GPL");
