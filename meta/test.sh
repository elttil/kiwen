#!/bin/bash
# SPDX-License-Identifier: 0BSD
# Boots a private copy of the disk with /test/run in place of the desktop and
# reports what the suite printed.
#
#   meta/test.sh [options] [-- runner arguments...]
#
#   --cores=N           guest cores (4)
#   --mem=SIZE          guest memory (2G)
#   --timeout=SECS      give up on a run that has not printed DONE (900)
#   --out=DIR           where logs go (logs/test/<time>)
#   --no-build          use what is already in sysroot/test
#   --keep-disk         keep the disk copy the guest wrote to
#   --save-baseline     record this run's metrics as the baseline
#   --repeat=N          boot N times, stop at the first failing boot
#   --with-bin          also copy sysroot/bin/* over the disk copy's /bin
#   --kernel=ELF        boot this kernel instead of kernel/salsola.elf
#
# Runner arguments are passed to /test/run: suite or test filters
# ("ipc", "ipc.roundtrip", "mem.*"), --stress[=factor], --jobs=N, --seed=N,
# --timeout-scale=N, --parallel.
#
# Exit status: 0 all passed, 1 a test failed, 2 the run never finished.
scriptdir="$(dirname "$0")"
cd "$scriptdir/.." || exit 2
source meta/env.sh

CORES=4
MEM=2G
TIMEOUT=900
OUT=""
BUILD=1
KEEP_DISK=0
SAVE_BASELINE=0
REPEAT=1
WITH_BIN=0
KERNEL_ELF=""
RUNNER_ARGS=()
while [ $# -gt 0 ]; do
	case "$1" in
	--cores=*) CORES="${1#--cores=}" ;;
	--mem=*) MEM="${1#--mem=}" ;;
	--timeout=*) TIMEOUT="${1#--timeout=}" ;;
	--out=*) OUT="${1#--out=}" ;;
	--no-build) BUILD=0 ;;
	--keep-disk) KEEP_DISK=1 ;;
	--save-baseline) SAVE_BASELINE=1 ;;
	--repeat=*) REPEAT="${1#--repeat=}" ;;
	--with-bin) WITH_BIN=1 ;;
	--kernel=*) KERNEL_ELF="${1#--kernel=}" ;;
	--) shift; RUNNER_ARGS+=("$@"); break ;;
	*) RUNNER_ARGS+=("$1") ;;
	esac
	shift
done

[ -n "$OUT" ] || OUT="logs/test/$(date +%Y%m%d-%H%M%S)-$$"
mkdir -p "$OUT" || exit 2

# Only the suites a filter names, so a broken suite elsewhere does not stop
# the run; every suite when nothing is named.
build_targets() {
	local named=()
	for a in "${RUNNER_ARGS[@]}"; do
		case "$a" in -*) continue ;; esac
		local suite="${a%%.*}"
		[ -f "userland/test/$suite/Makefile" ] && named+=("$suite")
	done
	if [ ${#named[@]} -eq 0 ]; then
		make -s -C userland/test install-all
	else
		make -s -C userland/test install || return 1
		for suite in "${named[@]}"; do
			make -s -C "userland/test/$suite" install || return 1
		done
	fi
}

# Held by anything that writes sysroot/ or kernel/isodir/, so concurrent
# builds and runs never see each other's half-written files.
BUILD_LOCK=logs/.build.lock
mkdir -p logs
exec 9>"$BUILD_LOCK"
flock 9

if [ "$BUILD" = 1 ]; then
	build_targets >"$OUT/build.log" 2>&1 || {
		tail -30 "$OUT/build.log"
		echo "test.sh: build failed, see $OUT/build.log"
		exit 2
	}
fi
if [ ! -x sysroot/test/run ]; then
	echo "test.sh: sysroot/test/run is missing"
	exit 2
fi

# A grub.cfg identical to the normal one but for "test ..." on init's line.
ISODIR="$OUT/isodir"
rm -rf "$ISODIR"
cp -r kernel/isodir "$ISODIR" || exit 2
if [ -n "$KERNEL_ELF" ]; then
	cp "$KERNEL_ELF" "$ISODIR/boot/salsola.elf" || exit 2
fi
sed -i "s|^\(\s*module2 /boot/initblob.img \"initblob\"\).*|\1 test ${RUNNER_ARGS[*]}|" \
	"$ISODIR/boot/grub/grub.cfg"
grub-mkrescue -o "$OUT/test.iso" "$ISODIR" >"$OUT/grub.log" 2>&1 || {
	cat "$OUT/grub.log"
	exit 2
}
rm -rf "$ISODIR"

prepare_disk() {
	cp --sparse=always "$DISK_IMG" "$OUT/disk.img" || exit 2
	{
		echo "mkdir /test"
		for f in sysroot/test/*; do
			echo "rm /test/$(basename "$f")"
			echo "write $f /test/$(basename "$f")"
		done
		if [ "$WITH_BIN" = 1 ]; then
			for f in sysroot/bin/*; do
				[ -f "$f" ] || continue
				echo "rm /bin/$(basename "$f")"
				echo "write $f /bin/$(basename "$f")"
			done
		fi
		# The units: without them init starts nothing off the disk.
		find sysroot/services -type d | sort | while read -r d; do
			echo "mkdir ${d#sysroot}"
		done
		find sysroot/services -type f | sort | while read -r f; do
			echo "rm ${f#sysroot}"
			echo "write $f ${f#sysroot}"
		done
	} >"$OUT/debugfs.cmd"
	debugfs -w -f "$OUT/debugfs.cmd" "$OUT/disk.img" >"$OUT/debugfs.log" 2>&1
	if ! e2fsck -fn "$OUT/disk.img" >"$OUT/fsck_before.log" 2>&1; then
		FSCK_BEFORE_BAD=1
	else
		FSCK_BEFORE_BAD=0
	fi
}

boot_once() {
	local log="$1"
	: >"$log"
	env -u LD_LIBRARY_PATH $QEMU -enable-kvm -cpu qemu64,+invtsc -machine kernel_irqchip=on \
		-smp "$CORES,sockets=1,cores=$CORES,threads=1,maxcpus=$CORES" \
		-no-reboot -no-shutdown -m "$MEM" -display none \
		-cdrom "$OUT/test.iso" \
		-chardev file,id=char0,path="$log" -serial chardev:char0 \
		-drive id=disk,file="$OUT/disk.img",if=none,format=raw \
		-device ahci,id=ahci -device ide-hd,drive=disk,bus=ahci.0 \
		-netdev user,id=n0 -device rtl8139,netdev=n0 \
		>"$OUT/qemu.log" 2>&1 &
	local qemu=$!
	local start=$SECONDS
	local outcome=hang
	while kill -0 "$qemu" 2>/dev/null; do
		if grep -aq "^=== RESULTS END ===" "$log"; then
			outcome=done
			break
		fi
		if grep -q "=== KERNEL PANIC" "$log"; then
			sleep 1
			outcome=panic
			break
		fi
		if [ $((SECONDS - start)) -ge "$TIMEOUT" ]; then
			outcome=timeout
			break
		fi
		sleep 1
	done
	kill "$qemu" 2>/dev/null
	wait "$qemu" 2>/dev/null
	echo "$outcome"
}

summarize() {
	local log="$1"
	local source="$log"
	# The replay is clean; the live lines are all a panic or hang leaves.
	if grep -aq "^=== RESULTS END ===" "$log"; then
		sed -n '/^=== RESULTS BEGIN ===$/,/^=== RESULTS END ===$/p' "$log" >"$OUT/replay.txt"
		source="$OUT/replay.txt"
	fi
	grep -aE '^(TEST|CHECK|NOTE|METRIC|LEAK|PASS|FAIL|SKIP|CRASH|TIMEOUT|SUITE|RUN|END|DONE) ' \
		"$source" >"$OUT/results.txt"
	grep -aE '^METRIC ' "$OUT/results.txt" | awk '{print $2, $3}' >"$OUT/metrics.txt"

	# Every failure with the CHECK and NOTE lines its test printed.
	awk '
		/^(CHECK|NOTE) / { detail[$2] = detail[$2] "    " $0 "\n" }
		/^(FAIL|CRASH|TIMEOUT) / { printf "%s\n%s", $0, detail[$2] }
		/^LEAK / { print }
	' "$OUT/results.txt"
}

compare_metrics() {
	local baseline="meta/test_baseline/${CORES}c-${MEM}.txt"
	if [ "$SAVE_BASELINE" = 1 ]; then
		mkdir -p meta/test_baseline
		cp "$OUT/metrics.txt" "$baseline"
		echo "test.sh: baseline saved to $baseline"
		return
	fi
	[ -f "$baseline" ] || return
	# Warns only: a 2x swing in a VM is worth a look, not a failed run.
	awk '
		NR == FNR { split($2, kv, "="); base[$1 " " kv[1]] = kv[2]; next }
		{
			split($2, kv, "="); k = $1 " " kv[1]; v = kv[2]
			if ((k in base) && base[k] > 0 && (v > 2 * base[k] || 2 * v < base[k]))
				printf "SLOWER? %s %s, baseline %s\n", k, v, base[k]
		}
	' "$baseline" "$OUT/metrics.txt"
}

status=0
for ((run = 1; run <= REPEAT; run++)); do
	prepare_disk
	flock -u 9
	log="$OUT/serial.log"
	[ "$REPEAT" -gt 1 ] && log="$OUT/serial.$run.log"
	outcome=$(boot_once "$log")
	summarize "$log"
	done_line=$(grep -a "^DONE " "$OUT/results.txt" | tail -1)

	if e2fsck -fn "$OUT/disk.img" >"$OUT/fsck_after.log" 2>&1; then
		:
	elif [ "$FSCK_BEFORE_BAD" = 0 ]; then
		echo "FSCK    the guest left the filesystem inconsistent, see $OUT/fsck_after.log"
		status=1
	fi
	[ "$KEEP_DISK" = 1 ] || rm -f "$OUT/disk.img"

	case "$outcome" in
	done)
		echo "$done_line"
		if echo "$done_line" | grep -qE 'fail=0 crash=0 timeout=0'; then
			[ "$run" = 1 ] && compare_metrics
		else
			status=1
		fi
		;;
	panic)
		echo "test.sh: kernel panic, see $log"
		grep -a -A30 "=== KERNEL PANIC" "$log" | head -40
		status=2
		;;
	timeout)
		echo "test.sh: no DONE after ${TIMEOUT}s; last lines of $log:"
		tail -20 "$log"
		status=2
		;;
	*)
		echo "test.sh: QEMU exited before DONE; see $log and $OUT/qemu.log"
		tail -20 "$log"
		status=2
		;;
	esac
	[ "$status" = 0 ] || break
	[ "$REPEAT" -gt 1 ] && echo "test.sh: boot $run/$REPEAT passed"
done
echo "test.sh: logs in $OUT"
exit $status
