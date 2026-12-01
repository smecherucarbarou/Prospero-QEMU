#!/bin/sh
# Runs AFTER the unmodified Alpine ISO has booted its own init and OpenRC.
set -eu
mode=$1
nonce=$2
e=/tmp/phase6-evidence
mkdir -p "$e" /mnt/phase6
trap 'echo "P6_FAILURE shell=$?" >&2' EXIT
uname -a > "$e/uname.txt"
cat /etc/alpine-release > "$e/release.txt"
cat /proc/cmdline > "$e/cmdline.txt"
cat /proc/1/status > "$e/init-status.txt"
readlink /proc/1/exe > "$e/init-exe.txt"
cat /proc/self/maps > "$e/user-maps.txt"
cat /proc/meminfo > "$e/meminfo.txt"
cat /sys/devices/system/cpu/online > "$e/cpus.txt"
cat /proc/cpuinfo > "$e/cpuinfo.txt"
cat /proc/ioports > "$e/ioports.txt"
cat /proc/iomem > "$e/iomem.txt"
cat /proc/interrupts > "$e/interrupts-before.txt"
cat /proc/stat > "$e/stat-before.txt"
cat /proc/diskstats > "$e/diskstats-before.txt"
cat /sys/devices/system/clocksource/clocksource0/current_clocksource > "$e/clocksource.txt"
rc-status -a > "$e/openrc.txt"
ls -l /sys/firmware/acpi/tables > "$e/acpi.txt"
for d in /sys/bus/pci/devices/*; do
    echo "$(basename "$d") $(cat "$d/vendor") $(cat "$d/device") $(cat "$d/class")"
done > "$e/pci.txt"
ps -o pid,ppid,stat,comm,args > "$e/processes.txt"
snapshot_threads() {
    for d in /proc/[0-9]*; do
        if grep -q '^Kthread:.*1$' "$d/status" 2>/dev/null; then
            printf '%s|' "${d##*/}"
            tr '\n' ' ' < "$d/comm"
            printf '|'
            cat "$d/schedstat"
        fi
    done
}
snapshot_threads > "$e/kthreads-before.txt"
# sched_switch is actual kernel instrumentation, independent of our prints.
t=/sys/kernel/tracing
echo 0 > "$t/tracing_on"
echo 256 > "$t/buffer_size_kb"
echo > "$t/trace"
echo 1 > "$t/events/sched/sched_switch/enable"
echo 1 > "$t/events/sched/sched_process_fork/enable"
echo 1 > "$t/tracing_on"
if [ "$mode" = missing ]; then
    if [ -b /dev/vda ]; then echo 'Unexpected disk'; exit 1; fi
    echo 'P6_EXPECTED_FAILURE missing-block-device'
else
    # Only the runner-created 64 MiB virtual disk with our serial may be formatted.
    test "$(cat /sys/class/block/vda/size)" = 131072
    test "$(cat /sys/class/block/vda/serial)" = PS5LAB-PHASE6
    cat /sys/class/block/vda/queue/write_cache > "$e/write-cache.txt"
    if [ "$mode" = write ]; then mkfs.vfat -n P6DISK /dev/vda; fi
    mount -t vfat /dev/vda /mnt/phase6
    if [ "$mode" = write ]; then
        printf '%s\n' "$nonce" > /mnt/phase6/PROOF.TXT
        dd if=/dev/urandom of=/mnt/phase6/DATA.BIN bs=4096 count=256
        sync
        fsync /mnt/phase6/PROOF.TXT /mnt/phase6/DATA.BIN
    fi
    test "$(cat /mnt/phase6/PROOF.TXT)" = "$nonce"
    cat /mnt/phase6/PROOF.TXT > "$e/proof.txt"
    sha256sum /mnt/phase6/DATA.BIN > "$e/data-sha256.txt"
    dd if=/mnt/phase6/DATA.BIN of=/dev/null bs=4096
fi
# Four CPU-bound processes compete on two CPUs. No additional package is needed.
sh -c 'while :; do :; done' & a=$!
sh -c 'while :; do :; done' & b=$!
sh -c 'while :; do :; done' & c=$!
sh -c 'while :; do :; done' & d=$!
printf '%s\n' "$a" "$b" "$c" "$d" > "$e/worker-pids.txt"
sleep 1
for p in "$a" "$b" "$c" "$d"; do
    cat /proc/$p/schedstat > "$e/worker-$p-before.txt"
done
sleep 2
for p in "$a" "$b" "$c" "$d"; do
    cat /proc/$p/schedstat > "$e/worker-$p-after.txt"
    cat /proc/$p/status > "$e/worker-$p-status.txt"
    cat /proc/$p/stat > "$e/worker-$p-stat.txt"
    readlink /proc/$p/exe > "$e/worker-$p-exe.txt"
done
kill "$a" "$b" "$c" "$d"
wait "$a" 2>/dev/null || :
wait "$b" 2>/dev/null || :
wait "$c" 2>/dev/null || :
wait "$d" 2>/dev/null || :
echo 0 > "$t/tracing_on"
cat "$t/trace" > "$e/scheduler-trace.txt"
echo 0 > "$t/events/sched/sched_switch/enable"
echo 0 > "$t/events/sched/sched_process_fork/enable"
snapshot_threads > "$e/kthreads-after.txt"
cat /proc/interrupts > "$e/interrupts-after.txt"
cat /proc/stat > "$e/stat-after.txt"
cat /proc/diskstats > "$e/diskstats-after.txt"
cat /proc/mounts > "$e/mounts.txt"
dmesg > "$e/dmesg.txt"
if [ "$mode" != missing ]; then
    umount /mnt/phase6
    echo 'unmounted' > "$e/unmount.txt"
fi
tar czf /tmp/phase6-evidence.tgz -C "$e" .
echo "P6_ARCHIVE_BEGIN_$nonce"
base64 /tmp/phase6-evidence.tgz
echo "P6_ARCHIVE_END_$nonce"
trap - EXIT
echo "P6_COMPLETE_$nonce"
# Normal init/OpenRC shutdown, not a debug-exit port or host kill.
poweroff
