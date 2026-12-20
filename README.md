# rawdump_log

[English](#english) | [中文](#中文)

## English

A small Linux kernel module that keeps the kernel log across a reboot or a panic by writing it
onto a raw partition. It is meant for phones where pstore/ramoops is missing or unreliable (the
RAM is cleared by the hard reset, or the bootloader does not keep the reserved region), and where
a crash during early boot leaves nothing behind.

It is the log writer of `k618_probe`, a bring-up debug module written by Jiaqi for the
android17-6.18 kernel on SM8550, with everything else taken out (see [Credits](#credits)).

### How it works

Two channels go onto the partition named by `log_part`, starting `log_offset_kb` into it:

```
+0                 slot 0   (log_slot_kb)  whole copy, odd/even seq alternate between slot 0 and 1
+1*log_slot_kb     slot 1   (log_slot_kb)
+2*log_slot_kb     slot 2   (log_slot_kb)  one copy written by the stall watch
+3*log_slot_kb     ring     (log_ring_kb)  4 KB blocks; first log_ring_keep_kb kept, rest wraps
```

- **Whole copies.** At `log_start_ms` after boot, then every `log_every_ms`, the newest
  `log_buf_kb` of the printk buffer is written as one copy:
  `K618LOG seq <n> <uname -r> at <ms> ms\n` + log text + `K618END\n`, zero-padded to 4 KB. Copies
  alternate between two slots, so a write cut short by a reset never destroys the previous good
  copy. Each copy is followed by an fsync.
- **Forward ring.** A real-time kernel thread wakes every `log_ring_ms` and writes the printk
  records produced since its last write, one 4 KB block at a time, with O_DIRECT|O_DSYNC (a block
  that was written is on the disk). Each block is
  `K618RNG <idx> at <ms> ms, <bytes> bytes, run <8 hex>\n`, padded with `\n` to 96 bytes, then whole
  records, then `K618END\n` and zeros. `run` is random per boot, so the reader can drop blocks of
  earlier boots. The first `log_ring_keep_kb` are written once (the start of the boot); the rest of
  the ring wraps.
- **Panic / oops.** A panic notifier (priority 100) re-enables interrupts on the panicking CPU and
  writes the rest of the log into the ring directly (at most `log_panic_blocks` blocks), so the tail
  that says how the system died gets out. An oops in task context wakes the ring thread; an oops in
  interrupt context waits up to 300 ms for it.
- **Stall watch** (only with `log_every_ms`). If no copy finished for `log_stall_ms`, it prints where
  the writer is stuck plus the stacks of tasks in D state, and writes one copy into slot 2 through a
  separate direct handle.
- **Finding the partition in first stage.** Before init creates `/dev/block/by-name/<log_part>`,
  the module opens the disk behind `/dev/block/by-name/<log_from>` (or scans `sda`..`sdp`, `vda`..)
  read-only and looks up the partition whose GPT name is `log_part`. It retries every `log_poll_ms`.
- **/proc/net/rawdump_log** reads the current boot's ring back from the disk as text (readable from
  `adb shell` without root on Android, since `/proc/net` gets the `proc_net` label).

The magic strings `K618LOG`, `K618RNG`, `K618END` are kept from k618_probe on purpose: the on-disk
format is byte-identical, so images written by either module decode with the same reader.

### Build

Out of tree, against the build directory of the kernel you run:

```sh
make KDIR=/path/to/kernel/out ARCH=arm64 LLVM=1 LLVM_IAS=1
# or, with separate source and object trees (GKI / Kleaf-style out dir):
make -C /path/to/common O=/path/to/out ARCH=arm64 LLVM=1 LLVM_IAS=1 M=$PWD modules
```

The module imports the `ANDROID_GKI_VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver`
namespace (needed on Android GKI 6.18 for `kernel_write`/`vfs_fsync` and friends). It is written for
6.18 (`bdev_file_open_by_*`, `file_bdev`, the string form of `MODULE_IMPORT_NS`); older kernels need
small changes.

### Load

```sh
insmod rawdump_log.ko log_part=rawdump log_start_ms=300 log_poll_ms=20 log_every_ms=2000 \
    log_slot_kb=4096 log_buf_kb=4096 log_ring_kb=131072 log_ring_ms=20 \
    log_ring_keep_kb=32768 log_ring_batch=24 log_stall_ms=5000
```

To catch early boot, load it as a first-stage module: put `rawdump_log.ko` in the boot/vendor_boot
ramdisk's `lib/modules/`, add it near the top of `modules.load`, and put the options in
`modules.options`:

```
options rawdump_log log_part=rawdump log_from=metadata log_start_ms=300 log_poll_ms=20 log_every_ms=2000 log_slot_kb=4096 log_buf_kb=4096 log_ring_kb=131072 log_ring_ms=20 log_ring_keep_kb=32768 log_ring_batch=24 log_stall_ms=5000
```

Built into the kernel instead, the same options go on the command line as `rawdump_log.log_part=...`
(not tested that way).

The example uses `3 * 4096 + 131072` KB = 140 MB of the partition. Make sure
`log_offset_kb + 3 * log_slot_kb + log_ring_kb` fits.

### Parameters

All are read-only after load (`/sys/module/rawdump_log/parameters/`).

| Parameter | Default | Meaning |
|---|---|---|
| `log_part` | `""` | GPT name of the partition to write. **Empty = the module does nothing.** |
| `log_path` | `""` | Write to this file instead (testing, e.g. in QEMU). Must be on a disk-backed fs. |
| `log_major`, `log_minor` | `0`, `0` | Open the partition by device number; its GPT name must still be `log_part`. |
| `log_from` | `metadata` | A by-name partition on the same disk, used to find `log_part` before its by-name link exists. Opened read-only. |
| `log_start_ms` | `1500` | Time since boot of the first copy. |
| `log_poll_ms` | `200` | Retry interval while the partition is not there yet. |
| `log_every_ms` | `0` | Interval between copies; 0 = only one copy. |
| `log_offset_kb` | `0` | Where in the partition the layout starts. |
| `log_slot_kb` | `2048` | Size of each of the three copy slots. |
| `log_buf_kb` | `1024` | Size of one copy (newest part of the log); 8 .. `log_slot_kb`. |
| `log_stall_ms` | `1500` | Stall watch threshold (only active with `log_every_ms`); 0 = off. |
| `log_ring_kb` | `16384` | Ring size; 0 = no ring (and no panic flush). |
| `log_ring_ms` | `20` | Ring thread period; 0 = no ring. |
| `log_ring_batch` | `24` | Max blocks per ring tick. |
| `log_ring_keep_kb` | `32768` | Start of the ring written once and never overwritten (capped at half the ring). |
| `log_ring_skip` | `""` | Comma-separated texts (up to 8, 39 chars each); records containing one are left out of the ring. |
| `log_panic_blocks` | `4096` | Max blocks the panic notifier writes. |

### Reading the log back

On the next boot (any kernel, with root):

```sh
tools/pull_rawdump.sh rawdump ./crash.txt
# RD_MB=140 tools/pull_rawdump.sh ...   to read only the part the module uses
```

This runs `su -c dd if=/dev/block/by-name/<part> of=/data/local/tmp/rd.bin bs=1M` (read only), pulls
the file, deletes it from the phone and runs the decoder. You get `crash.txt` (newest whole copy)
and `crash-ring.txt` (ring blocks of the newest run in index order, with a marker where blocks were
overwritten). The ring usually reaches further than the last copy: it is the one that has the panic.

With an image you already have: `python3 tools/rawdump_read.py rd.bin out.txt`.

While the system runs, `cat /proc/net/rawdump_log` shows the current boot's ring.

### Safety

- The module writes only to the partition whose GPT name equals `log_part`. This is checked on the
  opened block device itself, also when it was opened by `log_major`/`log_minor`; the ring and stall
  handles reopen that same device. `log_from` and the disk scan are read-only.
- With `log_part` and `log_path` both empty (the default) the module only prints one line. A
  mistaken `insmod` writes nothing.
- On Xiaomi SM8550 phones `rawdump` is the ROM's crash dump scratch partition and is safe to
  overwrite (the ROM's own mtdoops record at its start gets overwritten too; use `log_offset_kb` to
  keep it). On any other device pick a partition that is really unused. **Never point it at
  userdata, metadata, persist, misc, modem/EFS partitions, or anything that is mounted.**
- Try new settings with `log_path=` on a file in QEMU first.

### Tested on

Xiaomi 13 Ultra (ishtar, SM8550), Android Common Kernel android17-6.18, loaded as a first-stage
module with the options shown above. As part of k618_probe it recorded early-boot hangs, panics and
oopses there; this extraction was build-tested against the same kernel.

### Credits

- Original code: Jiaqi, `kernel-6.18/k618_probe.c` and `kernel-6.18/k618_rdread.py` in
  <https://github.com/JiaqiLi404/android_kernel_618_for_sm8550>, commit
  `ab67928a076e8e362ce5941b0fcdd115a2f7870b`.
- Log-only extraction, renaming and tools: NikoRurQwQRuaaMeow.

### License

GPL-2.0, see [LICENSE](LICENSE).

---

## 中文

一个小型 Linux 内核模块：把内核日志写到一个裸分区上，使其在重启或 panic 之后仍能读回。适用于
pstore/ramoops 不存在或不可靠的手机（硬复位会清空 RAM，或 bootloader 不保留预留内存），以及启动早期
崩溃什么都留不下的情况。

它是 Jiaqi 为 SM8550 上 android17-6.18 内核写的调试模块 `k618_probe` 中的日志写入部分，其余功能全部
去掉（见[致谢](#致谢)）。

### 工作原理

两条通道写入 `log_part` 指定的分区，从分区内 `log_offset_kb` 处开始：

```
+0                 slot 0   (log_slot_kb)  完整副本，seq 奇偶交替写入 slot 0 / 1
+1*log_slot_kb     slot 1   (log_slot_kb)
+2*log_slot_kb     slot 2   (log_slot_kb)  卡顿检测写的一份副本
+3*log_slot_kb     ring     (log_ring_kb)  4 KB 块；前 log_ring_keep_kb 只写一次，其余循环覆盖
```

- **完整副本**：开机 `log_start_ms` 时写第一份，之后每 `log_every_ms` 一份。内容是 printk 缓冲区
  最新的 `log_buf_kb`：`K618LOG seq <n> <uname -r> at <ms> ms\n` + 日志 + `K618END\n`，补零到 4 KB。
  两个 slot 交替写，复位打断的写入不会毁掉上一份好的副本。每份写完 fsync。
- **前向环形区**：一个实时优先级内核线程每 `log_ring_ms` 醒一次，把新产生的 printk 记录按 4 KB 块
  用 O_DIRECT|O_DSYNC 写下（写成功即已落盘）。块格式：
  `K618RNG <idx> at <ms> ms, <bytes> bytes, run <8位hex>\n`，用 `\n` 填到 96 字节，接完整记录、
  `K618END\n`、补零。`run` 每次开机随机，读取工具据此丢弃旧启动的块。前 `log_ring_keep_kb` 只写一次
  （保留启动开头），其余循环。
- **panic / oops**：panic notifier（优先级 100）在 panic 的 CPU 上重新开中断，直接把剩余日志写进
  环形区（最多 `log_panic_blocks` 块），说明系统怎么死的那段尾巴因此能留下。任务上下文的 oops 唤醒
  环形线程；中断上下文的 oops 最多等它 300 ms。
- **卡顿检测**（仅在设置 `log_every_ms` 时）：超过 `log_stall_ms` 没有完成一份副本，就打印写入者卡在
  哪一步和 D 状态任务的调用栈，并用独立的 direct 句柄往 slot 2 写一份。
- **第一阶段找分区**：init 建立 `/dev/block/by-name/<log_part>` 之前，模块以只读方式打开
  `/dev/block/by-name/<log_from>` 所在的磁盘（或扫描 `sda`..`sdp`、`vda`..），按 GPT 名查找
  `log_part`，每 `log_poll_ms` 重试。
- **/proc/net/rawdump_log**：把本次启动的环形区从磁盘读回为文本（Android 上 `/proc/net` 是
  `proc_net` 标签，无 root 的 `adb shell` 也能读）。

魔数 `K618LOG`、`K618RNG`、`K618END` 有意保留不变：磁盘格式与 k618_probe 逐字节一致，两者写的镜像
可用同一个读取工具解析。

### 编译

针对正在运行的内核的编译目录做 out-of-tree 编译：

```sh
make KDIR=/path/to/kernel/out ARCH=arm64 LLVM=1 LLVM_IAS=1
# 源码与输出目录分开时（GKI / Kleaf 的 out 目录）：
make -C /path/to/common O=/path/to/out ARCH=arm64 LLVM=1 LLVM_IAS=1 M=$PWD modules
```

模块导入了 `ANDROID_GKI_VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver` 命名空间
（Android GKI 6.18 上调用 `kernel_write`/`vfs_fsync` 等需要）。代码按 6.18 编写（`bdev_file_open_by_*`、
`file_bdev`、字符串形式的 `MODULE_IMPORT_NS`），更老的内核需要小改。

### 加载

```sh
insmod rawdump_log.ko log_part=rawdump log_start_ms=300 log_poll_ms=20 log_every_ms=2000 \
    log_slot_kb=4096 log_buf_kb=4096 log_ring_kb=131072 log_ring_ms=20 \
    log_ring_keep_kb=32768 log_ring_batch=24 log_stall_ms=5000
```

要抓启动早期，就作为第一阶段模块加载：把 `rawdump_log.ko` 放进 boot/vendor_boot ramdisk 的
`lib/modules/`，加到 `modules.load` 靠前位置，参数写进 `modules.options`：

```
options rawdump_log log_part=rawdump log_from=metadata log_start_ms=300 log_poll_ms=20 log_every_ms=2000 log_slot_kb=4096 log_buf_kb=4096 log_ring_kb=131072 log_ring_ms=20 log_ring_keep_kb=32768 log_ring_batch=24 log_stall_ms=5000
```

若编进内核，同样的参数写在命令行 `rawdump_log.log_part=...`（未这样测试过）。

上例占用分区 `3 * 4096 + 131072` KB = 140 MB。请确认 `log_offset_kb + 3 * log_slot_kb + log_ring_kb`
不超过分区大小。

### 参数

加载后均只读（`/sys/module/rawdump_log/parameters/`）。

| 参数 | 默认值 | 含义 |
|---|---|---|
| `log_part` | `""` | 要写入的分区的 GPT 名。**为空则模块什么都不做。** |
| `log_path` | `""` | 改写到该文件（测试用，如 QEMU），须位于有磁盘的文件系统上。 |
| `log_major`, `log_minor` | `0`, `0` | 按设备号打开分区；其 GPT 名仍必须等于 `log_part`。 |
| `log_from` | `metadata` | 同一磁盘上有 by-name 链接的分区，用来在 `log_part` 链接出现前找到它。只读打开。 |
| `log_start_ms` | `1500` | 第一份副本的开机时间。 |
| `log_poll_ms` | `200` | 分区未出现时的重试间隔。 |
| `log_every_ms` | `0` | 副本间隔；0 = 只写一份。 |
| `log_offset_kb` | `0` | 布局在分区内的起始偏移。 |
| `log_slot_kb` | `2048` | 三个副本 slot 各自大小。 |
| `log_buf_kb` | `1024` | 一份副本大小（日志最新部分）；8 .. `log_slot_kb`。 |
| `log_stall_ms` | `1500` | 卡顿检测阈值（需 `log_every_ms`）；0 = 关闭。 |
| `log_ring_kb` | `16384` | 环形区大小；0 = 不用环形区（也就没有 panic 刷写）。 |
| `log_ring_ms` | `20` | 环形线程周期；0 = 不用环形区。 |
| `log_ring_batch` | `24` | 每周期最多写的块数。 |
| `log_ring_keep_kb` | `32768` | 环形区开头只写一次、不被覆盖的部分（最多为环形区一半）。 |
| `log_ring_skip` | `""` | 逗号分隔的文本（最多 8 个，每个 39 字符）；含有它们的记录不写入环形区。 |
| `log_panic_blocks` | `4096` | panic notifier 最多写的块数。 |

### 读回日志

下次开机后（任意内核，需要 root）：

```sh
tools/pull_rawdump.sh rawdump ./crash.txt
# RD_MB=140 tools/pull_rawdump.sh ...   只读模块用到的部分
```

脚本执行 `su -c dd if=/dev/block/by-name/<part> of=/data/local/tmp/rd.bin bs=1M`（只读），拉回文件，
删除手机上的临时文件，再运行解析器。得到 `crash.txt`（最新完整副本）和 `crash-ring.txt`（最新一次
启动的环形块，按序号排列，被覆盖处有标记）。环形区通常比最后一份副本更靠后，panic 就在那里。

已有镜像时：`python3 tools/rawdump_read.py rd.bin out.txt`。

系统运行时，`cat /proc/net/rawdump_log` 可查看本次启动的环形区。

### 安全

- 模块只写 GPT 名等于 `log_part` 的分区。检查作用于实际打开的块设备，按 `log_major`/`log_minor`
  打开时也一样；环形区和卡顿检测的句柄重新打开的是同一个设备。`log_from` 和磁盘扫描都是只读。
- `log_part` 与 `log_path` 都为空（默认）时，模块只打印一行。误 `insmod` 不会写任何东西。
- 小米 SM8550 机型上 `rawdump` 是 ROM 存放崩溃转储的临时分区，可以安全覆盖（ROM 自己的 mtdoops
  记录在其开头，也会被覆盖；想保留就设 `log_offset_kb`）。其他设备请选择确实没用的分区。
  **绝不要指向 userdata、metadata、persist、misc、modem/EFS 类分区或任何已挂载的分区。**
- 新参数请先在 QEMU 里用 `log_path=` 写文件试。

### 测试环境

小米 13 Ultra（ishtar，SM8550），Android Common Kernel android17-6.18，以上述参数作为第一阶段模块
加载。作为 k618_probe 的一部分，它在该机上记录过启动早期卡死、panic 和 oops；本精简版已针对同一内核
编译验证。

### 致谢

- 原始代码：Jiaqi，<https://github.com/JiaqiLi404/android_kernel_618_for_sm8550> 中的
  `kernel-6.18/k618_probe.c` 与 `kernel-6.18/k618_rdread.py`，commit
  `ab67928a076e8e362ce5941b0fcdd115a2f7870b`。
- 日志部分提取、改名与工具：NikoRurQwQRuaaMeow。

### 许可证

GPL-2.0，见 [LICENSE](LICENSE)。
