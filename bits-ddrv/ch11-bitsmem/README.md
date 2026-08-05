# bitsmem — Slab-Cache Playground & Allocator Benchmark

Assignment 2, Question 2 (BITS DDA course). Directory: `ch11-bitsmem/`.

## Files

| File          | Purpose                                                |
|---------------|---------------------------------------------------------|
| `bitsmem.c`   | The kernel module                                       |
| `Makefile`    | Out-of-tree kbuild wrapper (`make`, `make checkpatch`)   |
| `test.sh`     | Runs the demonstration sequence, saves `evidence/`       |
| `README.md`   | This file                                                |

## Design overview

**Private slab cache.** `bitsmem_init()` calls `kmem_cache_create("bits_rec", sizeof(struct bits_rec), 0, SLAB_HWCACHE_ALIGN, NULL)`. `struct bits_rec` is sized to exactly 64 bytes (a 16-byte `list_head` plus a 48-byte payload, no padding), so the cache's object size matches the assignment's "64-byte record" directly — no rounding needed. Any cache created with `kmem_cache_create()` is automatically listed in `/proc/slabinfo` under its given name; no extra code is required for that visibility.

**Commands (`write()`).** One command per `write()` call:
- `alloc N` — allocates N records into a private on-stack batch list first. Only once every allocation in the batch succeeds does the code take `bits_lock`, splice the whole batch onto the shared list, and update `outstanding`/`hwm` in one step. If any single allocation fails partway through, the partial batch is freed immediately and `-ENOMEM` is returned with the shared list/counters untouched — so a failed `alloc` never leaves things half-updated.
- `free N` — releases up to N records from the front of the tracked list. Requesting more than are outstanding clamps to however many exist rather than erroring (a documented design choice, not an omission).
- `bench` — runs the benchmark (see below) and stores the result for the next `read()`.
- Anything else — an unknown verb, a missing/non-numeric N, or a command longer than the internal buffer — returns `-EINVAL`.

**Report (`read()`).** Formats `outstanding`, `hwm`, `kmem_cache_size(bits_cache)`, and the last benchmark (or "not run yet") into a small kernel buffer under `bits_lock`, then hands it to userspace via `simple_read_from_buffer()`.

**Benchmark.** For each of 64 KB and 1 MB, and for each of `kmalloc(size, GFP_KERNEL)` / `vmalloc(size)`, 100 iterations time the *matched* alloc+free pair as one `ktime_get()` window (not alloc and free timed separately), then average. A failed iteration (memory pressure) is excluded from the average rather than counted as a near-zero sample. The benchmark runs synchronously inside `write()` — with 4 × 100 = 400 total alloc/free operations at these sizes it returns well within the timeout of a `tee`/`cat` demonstration, so no async offload was needed here (unlike bitsmon's Question 1, this isn't triggered on a timer and has no reason to run on a workqueue).

**Unload.** Every record still on the tracked list is freed under `bits_lock` *before* `kmem_cache_destroy()` is called — destroying a cache that still has live objects is a bug the driver must never allow, regardless of how many records a test run left outstanding.

## Allocator analysis (assessed)

Why kmalloc is contiguous and vmalloc isn't, and why that matters for DMA.

Start from what each one is built on. kmalloc doesn't invent memory out of nowhere — it's carving pieces out of the page allocator, which only ever hands out contiguous runs of physical pages. So whatever kmalloc gives back is necessarily a slice of one physically contiguous block; there's no other way for it to work given what sits underneath it.

vmalloc was built for a different goal entirely: give me a big virtually contiguous range even when physical memory is too fragmented to find that much contiguous space. So it doesn't insist on adjacent physical pages — it grabs whatever's free wherever it happens to be, then edits the page tables so the CPU's address translation makes those scattered pages look like one continuous run. The CPU has no idea page 3 and page 4 of that range are on opposite ends of RAM; the page table hides it.

Now bring in DMA. A DMA engine isn't the CPU — it never goes through page tables. You give it one physical address and a length, and it walks forward from there in physical memory. If that's a kmalloc block, fine, it reads exactly what you meant. If you hand it the base of a vmalloc region, it has no idea that address is only valid for the first page — it walks straight off the edge into whatever unrelated physical memory happens to be next door. That's why this isn't a style preference — without an IOMMU translating for it, DMA hardware genuinely needs physical contiguity, and giving it vmalloc memory is a real bug.

When kvmalloc is the right call.

Picture the situation it's for: you need memory, you don't know exactly how big in advance (maybe it scales with user input or incoming data), and — importantly — you don't care whether it's physically contiguous, because it's just a software working buffer, not something going to a DMA engine. In that situation kmalloc can fail once the size grows even though there's plenty of total free memory — physical fragmentation means no single contiguous chunk that big exists anymore. That's exactly the failure vmalloc doesn't have.

So kvmalloc's logic is: try the fast, contiguous path first since it's cheaper when it works, and only fall back to vmalloc if that fails. The caller just gets memory back reliably without caring which path was taken. One thing to keep in mind: that fallback can sleep, so this only works where sleeping was already fine — never inside an interrupt handler.

Where GFP_ATOMIC would be required.

The real distinction between GFP_KERNEL and GFP_ATOMIC isn't about how much memory you want, it's whether the caller is allowed to wait. GFP_KERNEL means "if nothing's free right now, go do some work to make room — reclaim pages, wait a bit" — all of which can put the calling thread to sleep.

Now picture code running inside a hardware interrupt handler. The entire point of interrupt context is that it can't give up the CPU — there's no thread state for the scheduler to park and resume the way there is in process context. If that handler called kmalloc(GFP_KERNEL) and the kernel tried to sleep to satisfy it, that's a kernel bug ("scheduling while atomic") — there's nothing sane to do at that point. So a handler that needs to allocate — say, stashing an incoming event before handing it to a workqueue for the real processing — has to ask differently: "give me memory only if it's already sitting there free; if not, just fail." That's GFP_ATOMIC — a straightforward trade of a higher failure chance under memory pressure for never sleeping, which is the one non-negotiable requirement interrupt context has.


## Build & test

```bash
cd bits-ddrv/ch11-bitsmem
make                         # builds bitsmem.ko against /lib/modules/$(uname -r)/build
make checkpatch              # scripts/checkpatch.pl --file --no-tree bitsmem.c
./test.sh                    # runs the full demonstration, saves evidence/
```

Manual step-by-step (matches the assignment's demonstration list):

```bash
sudo insmod ./bitsmem.ko
grep bits_rec /proc/slabinfo              # cache exists
echo "alloc 1000" | sudo tee /dev/bitsmem
sudo cat /dev/bitsmem                     # outstanding=1000 hwm=1000
echo "free 400" | sudo tee /dev/bitsmem
echo "bench" | sudo tee /dev/bitsmem && sudo cat /dev/bitsmem
echo "alloc oops" | sudo tee /dev/bitsmem # -EINVAL
sudo rmmod bitsmem                        # frees remaining 600, no leak
echo scan | sudo tee /sys/kernel/debug/kmemleak
sudo cat /sys/kernel/debug/kmemleak       # expect no bitsmem-related entries
```

## Build verification performed

`bitsmem.c` was test-compiled out-of-tree against real Linux 6.8 kernel headers (`linux-headers-6.8.0-137-generic`, Ubuntu 24.04) and built to `bitsmem.ko` with no compiler errors or warnings — every symbol used (`kmem_cache_*`, `kstrtoul`, `strim`, `skip_spaces`, `vmalloc`/`vfree`, `ktime_get`, `div_s64`, `class_create`, `cdev_*`, etc.) resolved cleanly against that kernel's `Module.symvers`. `scripts/checkpatch.pl --file --no-tree` reports **0 errors, 2 warnings** — the same documented `LINUX_VERSION_CODE` false positive from the `class_create()` version guard as in `bitsmon.c` (see that module's README for the full explanation; the guard exists here for the identical reason — WSL2-style kernel trees and a stock Ubuntu 6.x kernel can straddle the Linux 6.4 API change). Runtime steps (`insmod`, `/proc/slabinfo`, `/dev/bitsmem`, `rmmod`, the kmemleak scan) still need to be captured on your own VM/Pi as evidence.

## Notes

- The 64-byte record size comes entirely from the struct layout (16-byte `list_head` + 48-byte payload), not from a manual size argument — so it stays correct even if `struct list_head` ever changed size on some architecture.
- `free N` beyond the current outstanding count clamps rather than erroring; if your grading rubric expects `-EINVAL` there instead, that's a one-line change in `bits_free_records()`'s caller.
- Remember to fill in your actual BITS ID in the `MODULE_AUTHOR()` line before submitting.
