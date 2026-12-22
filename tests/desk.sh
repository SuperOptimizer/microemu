#!/bin/sh
# desk.sh MICROEMU MICROS_DIR: micros (built in MICROS_DIR/build) on the desk machine, three times, under -warp.
# Its self tests with all 32 processors and three disks, of which the first two are not its test disk: they must come
# through unchanged, each has some of the guest's memory, as disks without their own ask for, and nothing else may write there, and the machine must be turned off by the kernel (status 0) after "tests: all passed", having
# gone the ways a real machine makes it go: no x2APIC, a clock it measured against the HPET, ACPI mode it asked for.
# The power button, pressed five seconds in: off again. A restart: status 122. The processors are the interpreter's;
# JIT=1 puts the translator in front of it.
emu=$1 m=$2/build
t=$(mktemp -d) || exit 1
trap 'rm -rf "$t"' EXIT
boot() { # NAME ARGUMENTS...: the log in $t/NAME.log, the status in $status
    name=$1
    shift
    "$emu" -machine desk ${JIT:+-jit} -warp -timeout "${TEST_TIMEOUT:-300}" -initrd "$m/initrd.tar" "$@" "$m/kernel.elf" < /dev/null > "$t/$name.raw" 2>&1
    status=$?
    tr -d '\r' < "$t/$name.raw" > "$t/$name.log"
    grep -aq '^microemu: nvme' "$t/$name.log" && fail "memory lent to a disk was written to" "$name"
}
fail() {
    echo "FAIL: $1 (status $status)"
    tail -n 30 "$t/$2.log"
    exit 1
}
head -c 67108864 /dev/urandom > "$t/first.img" # somebody's disks, as far as micros can tell
head -c 33554432 /dev/urandom > "$t/second.img"
cp "$m/disk.img" "$t/third.img" # its test disk, which it writes to
sums=$(cat "$t/first.img" "$t/second.img" | sha256sum)
boot test -m 2G -smp 32 -disk "$t/first.img" -disk "$t/second.img" -disk "$t/third.img" -append "test poweroff"
grep -a -e '\] apic' -e '\] time' -e '\] smp' -e '\] nvme' -e '\] power' -e '\] test' -e '\] machine' -e '\] processor' "$t/test.log" | tail -n 30
[ "$status" -eq 0 ] && grep -aq '\] tests: all passed$' "$t/test.log" || fail "the self tests" test
for line in 'apic: xAPIC, id 0$' 'time: TSC .* MHz (HPET)$' 'smp: 32 of 32 processors$' 'power: can turn the machine off, .* ACPI mode turned on$' \
    'test: nvme0n1 ok (not the test disk: read only' 'test: nvme1n1 ok (not the test disk: read only' 'test: nvme2n1 ok (the test disk: written and read back' \
    'processor: AMD Ryzen 9 9950X 16-Core Processor; 32 of 32 running' 'net0: RTL8126 (649) at 09:00.0, 02:00:6d:65:6d:75$' 'power: off$' 'nvme2: shut down$' \
    'nvme0: 49152 KiB of our memory lent to it, in 2 pieces ' 'nvme1: 32768 KiB of our memory lent to it, in 1 piece ' 'nvme2: 65536 KiB of our memory lent to it, in [1-4] piece'; do
    grep -aq "\] $line" "$t/test.log" || fail "the kernel did not say \"$line\"" test
done
[ "$sums" = "$(cat "$t/first.img" "$t/second.img" | sha256sum)" ] || fail "a disk that is not the test disk was written to" test
grep -aq '\] net0: link up' "$t/test.log" && fail "a link with no cable (tests/net.sh has the cable)" test
boot button -m 512M -smp 3 -button 5 -append "pager=3"
[ "$status" -eq 0 ] && grep -aq '\] power: the power button$' "$t/button.log" || fail "the power button" button
for how in "1G hmb=off" "256M"; do # without the memory its disks would like of it, by request or for want of it
    boot none -m "${how%% *}" -smp 2 -disk "$t/first.img" -disk "$t/second.img" -append "poweroff ${how#* }"
    [ "$status" -eq 0 ] && grep -aq '\] nvme1n1: ' "$t/none.log" && ! grep -aq 'nvme.*lent' "$t/none.log" || fail "disks that get none of its memory" none
done
boot restart -m 512M -smp 2 -append "restart"
[ "$status" -eq 122 ] && grep -aq '\] power: starting again$' "$t/restart.log" || fail "the restart" restart
echo "PASS"
