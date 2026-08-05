#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# test.sh - drives the bitsmem demonstration sequence from the
# assignment brief and saves each step's output under ./evidence/
# for inclusion in the submission zip.
#
# Run from inside bits-ddrv/ch11-bitsmem/ after `make`.

set -e

MODULE=bitsmem
DEV=/dev/bitsmem
EVID=evidence

mkdir -p "$EVID"

echo "=== 1. Load module ==="
sudo insmod ./${MODULE}.ko
sleep 1
lsmod | grep -w $MODULE | tee "$EVID/01_lsmod.txt"

echo "=== 2. Confirm the private slab cache is visible ==="
grep bits_rec /proc/slabinfo | tee "$EVID/02_slabinfo.txt"

echo "=== 3. Allocate 1000 records ==="
echo "alloc 1000" | sudo tee $DEV > /dev/null
sudo cat $DEV | tee "$EVID/03_after_alloc_1000.txt"

echo "=== 4. Free 400 of them ==="
echo "free 400" | sudo tee $DEV > /dev/null
sudo cat $DEV | tee "$EVID/04_after_free_400.txt"

echo "=== 5. Run the kmalloc vs vmalloc benchmark ==="
echo "bench" | sudo tee $DEV > /dev/null
sudo cat $DEV | tee "$EVID/05_after_bench.txt"

echo "=== 6. Malformed command -> -EINVAL ==="
if echo "alloc oops" | sudo tee $DEV > /dev/null 2> "$EVID/06_malformed_stderr.txt"; then
	echo "FAIL: malformed command was not rejected" | tee -a "$EVID/06_malformed_stderr.txt"
else
	echo "OK: malformed command rejected (see 06_malformed_stderr.txt)"
	cat "$EVID/06_malformed_stderr.txt"
fi

echo "=== 7. Unload: remaining 600 records must free with no leak ==="
sudo rmmod $MODULE
dmesg | tail -10 | tee "$EVID/07_dmesg_unload.txt"
lsmod | grep -w $MODULE && echo "FAIL: module still loaded" || echo "OK: module unloaded"

echo "=== 8. kmemleak scan (requires a kernel built with CONFIG_DEBUG_KMEMLEAK) ==="
if [ -f /sys/kernel/debug/kmemleak ]; then
	echo scan | sudo tee /sys/kernel/debug/kmemleak
	sleep 3
	sudo cat /sys/kernel/debug/kmemleak | tee "$EVID/08_kmemleak.txt"
	if [ -s "$EVID/08_kmemleak.txt" ]; then
		echo "kmemleak reported possible leaks - see $EVID/08_kmemleak.txt"
	else
		echo "kmemleak: no leaks reported (empty output = clean)"
	fi
else
	echo "kmemleak debugfs not present - rebuild/boot a kernel with CONFIG_DEBUG_KMEMLEAK=y to run this check" \
		| tee "$EVID/08_kmemleak.txt"
fi

echo "=== Done. Evidence saved under ./$EVID/ ==="
