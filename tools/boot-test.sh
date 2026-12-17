#!/usr/bin/env bash
# Boots the image in QEMU without a window and checks the serial log.
# Usage: tools/boot-test.sh <iso> bios|uefi [ovmf]. BOOT_TEST_MEMORY sets the memory of the machine (default 512M),
# BOOT_TEST_CPUS the CPU count (default 4), BOOT_TEST_QEMU_ARGS more arguments of QEMU (for example "-accel kvm -cpu host")
# Passes when the log has BOOT_TEST_EXPECT (default "Plurality: boot complete"). Fails on BOOT_TEST_FAIL (default
# "PANIC"), on any other panic, or after the timeout.
set -u

iso=$1
firmware=$2
ovmf=${3:-}
timeout_seconds=${BOOT_TEST_TIMEOUT:-20}
memory=${BOOT_TEST_MEMORY:-512M}
cpus=${BOOT_TEST_CPUS:-4}
expect=${BOOT_TEST_EXPECT:-Plurality: boot complete}
fail=${BOOT_TEST_FAIL:-PANIC}
log=$(dirname "$iso")/serial-$firmware.log

arguments=(-M q35 -m "$memory" -smp "$cpus" -no-reboot -display none -cdrom "$iso" -serial "file:$log")
if [ "$firmware" = uefi ]; then
    arguments+=(-bios "$ovmf")
fi
if [ -n "${BOOT_TEST_QEMU_ARGS:-}" ]; then
    read -r -a extra <<< "$BOOT_TEST_QEMU_ARGS"
    arguments+=("${extra[@]}")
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
    for unexpected in "$fail" "PANIC"; do
        if grep -qF "$unexpected" "$log" 2>/dev/null; then
            # Let the rest of the dump reach the log, then check once more that it is not the expected line
            sleep 0.5
            if grep -qF "$expect" "$log"; then
                result=pass
            else
                result="found \"$unexpected\""
            fi
            break 2
        fi
    done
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
