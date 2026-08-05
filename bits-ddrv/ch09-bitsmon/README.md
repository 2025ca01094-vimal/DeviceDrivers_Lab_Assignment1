# bitsmon — Kernel-Thread Sampler with Deferred Statistics

Assignment 2, Question 1 (BITS DDA course). Directory: `ch09-bitsmon/`.

## Files

| File         | Purpose                                              |
|--------------|-------------------------------------------------------|
| `bitsmon.c`  | The kernel module                                     |
| `Makefile`   | Out-of-tree kbuild wrapper (`make`, `make checkpatch`)|
| `test.sh`    | Runs the demonstration sequence, saves `evidence/`    |
| `README.md`  | This file                                             |

## Design overview
Two things touch bitsmon_sample_list: the kthread adding a sample every second, and the delayed work draining it every 5 seconds. So the lock's only job is making sure those two never collide mid-operation.

what does that operation actually cost? list_add_tail() is three or four pointer writes — nanoseconds. So the real question becomes: for something that fast, is it worth putting a thread to sleep — full context switch, scheduler involvement, cache eviction — just so it can wait its turn? No. Spinning for a few nanoseconds is cheaper than sleeping. That's the whole case for a spinlock here.

Then look at the work function's job — walk however many samples piled up, do some division, log a line, touch the stats mutex, free each node. If all of that ran under the same spinlock the kthread needs, two things go wrong. First: kfree(), pr_info(), and mutex_lock() can all potentially put the calling thread to sleep — and you're never allowed to sleep while holding a spinlock, full stop, the kernel will complain loudly or deadlock. So the moment the work function wants to take the stats mutex, holding the spinlock through that is already off the table. Second, even ignoring that: if 50 samples piled up, walking and math-ing all 50 while holding a lock the kthread also needs means the kthread is blocked from writing its next sample the whole time. That's backwards — the fast, periodic producer stalling because of the slower, occasional consumer.

So the fix falls out naturally: get the list out from under the lock as fast as possible, then let go. list_splice_init() does exactly that — still just pointer rewiring, O(1) regardless of how many samples are queued, so it fits under a spinlock exactly as well as list_add_tail() did. Everything after — the loop, the math, the freeing — runs on a private copy nothing else can touch, so there's nothing left to protect.

Who touches it? The work function writes it every 5s; read() reads it whenever userspace asks — both always in ordinary process context, nothing time-critical, nothing that can't wait a moment. So there's no reason to insist on a non-sleeping lock. A mutex fits better: if two things ever did contend for it, the loser just sleeps instead of burning CPU spinning for nothing.

## Build & test

Target environment: Ubuntu VM / Raspberry Pi with a Linux 6.x kernel
and matching headers installed (`linux-headers-$(uname -r)`).

```bash
cd bits-ddrv/ch09-bitsmon
make                         # builds bitsmon.ko against /lib/modules/$(uname -r)/build
make checkpatch              # scripts/checkpatch.pl --file --no-tree bitsmon.c
./test.sh                    # runs the full demonstration, saves evidence/
```

Manual step-by-step (matches the assignment's demonstration list):

```bash
sudo insmod ./bitsmon.ko
ps -eLo comm | grep bitsmon              # bitsmon-worker kthread visible
dmesg -wH                                 # watch the 5s stat summaries
cat /dev/bitsmon                          # n=... min_ms=... max_ms=... avg_ms=...
echo 250 | sudo tee /sys/class/bitsmon/bitsmon/interval_ms
cat /dev/bitsmon                          # after ~5s, avg_ms settles near 250
sudo rmmod bitsmon                        # thread + work torn down, no oops
echo scan | sudo tee /sys/kernel/debug/kmemleak
sudo cat /sys/kernel/debug/kmemleak       # expect no bitsmon-related entries
```

`make clean` removes build artifacts before packaging the submission
zip.

## Build verification performed

`bitsmon.c` was test-compiled out-of-tree against real Linux 6.8
kernel headers (`linux-headers-6.8.0-137-generic`, Ubuntu 24.04) and
built to `bitsmon.ko` with no compiler errors or warnings.
`scripts/checkpatch.pl --file --no-tree` from that same kernel tree
reports **0 errors, 2 warnings** (see the `class_create()` note
below — both warnings are a documented false positive for that exact
idiom). Runtime steps (`insmod`, `dmesg`, `/dev/bitsmon`, `rmmod`, the
kmemleak scan) still need to be captured on your own VM/Pi as
evidence, since loading a kernel module and exercising `/dev` and
`/sys/kernel/debug` requires a real, bootable kernel instance rather
than a build sandbox.

## Notes

- `class_create()` dropped its `owner` argument in Linux 6.4 (commit
  `1aaba11da9aa`) — before that it's a 2-argument macro,
  `class_create(owner, name)`. WSL2's kernel tree
  (`WSL2-Linux-Kernel`) and a stock Ubuntu 24.04 kernel (6.8) can be
  on opposite sides of that line, so `bitsmon_init()` picks the right
  call with `#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 4, 0)`. This
  is the one place the code intentionally accepts two checkpatch
  warnings ("LINUX_VERSION_CODE should be avoided" /
  "constant on right side") — both are well-known false positives for
  version-compat guards in out-of-tree modules (unlike in-tree kernel
  code, an out-of-tree module can't assume which kernel it will be
  built against). `total: 0 errors, 2 warnings` is expected and
  documented here rather than silently suppressed.
- `bitsmon_wq` is a dedicated `alloc_ordered_workqueue()` rather than
  the shared system workqueue, so `cancel_delayed_work_sync()` +
  `destroy_workqueue()` at unload deterministically drains and tears
  down only bitsmon's own work, without touching unrelated work items
  queued by other drivers on `system_wq`.
- Remember to fill in your actual BITS ID in the `MODULE_AUTHOR()`
  line before submitting.
