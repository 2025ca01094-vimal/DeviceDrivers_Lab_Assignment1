#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# test.sh - drives the bitsmon demonstration sequence from the
# assignment brief and saves each step's output under ./evidence/
# for inclusion in the submission zip.
#
# Run from inside bits-ddrv/ch09-bitsmon/ after `make`.

set -e

MODULE=bitsmon
DEV=/dev/bitsmon
SYSFS=/sys/class/bitsmon/bitsmon/interval_ms
EVID=evidence

mkdir -p "$EVID"

echo "=== 1. Load module ==="
sudo insmod ./${MODULE}.ko
sleep 1
lsmod | grep -w $MODULE | tee "$EVID/01_lsmod.txt"

echo "=== 2. Confirm kthread is visible to the scheduler ==="
ps -eLo pid,tid,comm | grep bitsmon | tee "$EVID/02_ps.txt"

echo "=== 3. Wait for a 5s deferred-work stats summary in dmesg ==="
sleep 6
dmesg | tail -n 20 | tee "$EVID/03_dmesg_summary.txt"

echo "=== 4. Read the stats snapshot from /dev/bitsmon ==="
cat $DEV | tee "$EVID/04_dev_bitsmon_default.txt"

echo "=== 5. Reconfigure interval_ms via sysfs (no reload) ==="
cat $SYSFS | tee "$EVID/05a_interval_before.txt"
echo 250 | sudo tee $SYSFS
cat $SYSFS | tee "$EVID/05b_interval_after.txt"
echo "waiting >1 stats period so the new interval is reflected..."
sleep 6
cat $DEV | tee "$EVID/05c_dev_bitsmon_250ms.txt"

echo "=== 6. Unload module: thread + work must stop cleanly, no oops ==="
sudo rmmod $MODULE
dmesg | tail -n 10 | tee "$EVID/06_dmesg_unload.txt"
lsmod | grep -w $MODULE && echo "FAIL: module still loaded" || echo "OK: module unloaded"

echo "=== 7. kmemleak scan (requires a kernel built with CONFIG_DEBUG_KMEMLEAK) ==="
if [ -f /sys/kernel/debug/kmemleak ]; then
	echo scan | sudo tee /sys/kernel/debug/kmemleak
	sleep 3
	sudo cat /sys/kernel/debug/kmemleak | tee "$EVID/07_kmemleak.txt"
	if [ -s "$EVID/07_kmemleak.txt" ]; then
		echo "kmemleak reported possible leaks - see $EVID/07_kmemleak.txt"
	else
		echo "kmemleak: no leaks reported (empty output = clean)"
	fi
else
	echo "kmemleak debugfs not present - rebuild/boot a kernel with CONFIG_DEBUG_KMEMLEAK=y to run this check" \
		| tee "$EVID/07_kmemleak.txt"
fi

echo "=== Done. Evidence saved under ./$EVID/ ==="
