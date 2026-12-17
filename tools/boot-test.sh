#!/usr/bin/env bash
# Boots the image in QEMU without a window and checks the serial log.
# Usage: tools/boot-test.sh <iso> bios|uefi [ovmf]
# Passes when the log has BOOT_TEST_EXPECT (default "Plurality: boot complete"), fails on BOOT_TEST_FAIL
# (default "PANIC") or after the timeout.
set -u

iso=$1
firmware=$2
ovmf=${3:-}
timeout_seconds=${BOOT_TEST_TIMEOUT:-20}
expect=${BOOT_TEST_EXPECT:-Plurality: boot complete}
fail=${BOOT_TEST_FAIL:-PANIC}
log=$(dirname "$iso")/serial-$firmware.log

arguments=(-M q35 -m 512M -smp 4 -no-reboot -display none -cdrom "$iso" -serial "file:$log")
if [ "$firmware" = uefi ]; then
    arguments+=(-bios "$ovmf")
fi

rm -f "$log"
qemu-system-x86_64 "${arguments[@]}" &
qemu=$!
trap 'kill $qemu 2>/dev/null; wait $qemu 2>/dev/null' EXIT

result=timeout
for ((tick = 0; tick < timeout_seconds * 10; tick++)); do
    if grep -qF "$expect" "$log" 2>/dev/null; then
        result=pass
        break
    fi
    if grep -qF "$fail" "$log" 2>/dev/null; then
        result="found \"$fail\""
        # Let the rest of the dump reach the log
        sleep 0.5
        break
    fi
    if ! kill -0 $qemu 2>/dev/null; then
        result=exited
        break
    fi
    sleep 0.1
done

if [ "$result" = pass ]; then
    echo "boot-test $firmware: pass ($expect)"
    exit 0
fi
echo "boot-test $firmware: $result; serial log ($log):"
cat "$log" 2>/dev/null
exit 1
