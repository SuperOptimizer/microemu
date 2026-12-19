#!/bin/sh
# run.sh MICROEMU MICROS_DIR: boots micros (built in MICROS_DIR/build) three times. Its self tests, with four
# processors and the test disk: status 0 and "tests: all passed". A fault on purpose: status 1 and a report with a
# backtrace. A program from its initrd as init: the program's own exit status, 7. Needs /dev/kvm.
emu=$1 m=$2/build
t=$(mktemp -d) || exit 1
trap 'rm -rf "$t"' EXIT
cp "$m/disk.img" "$t/disk.img" # the tests write to it
boot() { # NAME ARGUMENTS...: the log in $t/NAME.log, the status in $status
    name=$1
    shift
    "$emu" -timeout "${TEST_TIMEOUT:-300}" -initrd "$m/initrd.tar" "$@" "$m/kernel.elf" > "$t/$name.raw" 2>&1
    status=$?
    tr -d '\r' < "$t/$name.raw" > "$t/$name.log" # a serial port's lines end in both
}
fail() {
    echo "FAIL: $1 (status $status)"
    tail -n 30 "$t/$2.log"
    exit 1
}
boot test -m 1G -smp 4 -disk "$t/disk.img" -append "test"
grep -a -e '\] test' -e '\] glibc' "$t/test.log" | tail -n 20
[ "$status" -eq 0 ] && grep -aq '\] tests: all passed$' "$t/test.log" || fail "the self tests" test
boot panic -m 512M -smp 2 -append "test=panic"
[ "$status" -eq 1 ] && grep -aq 'panic: page fault .* address 8$' "$t/panic.log" && grep -aq 'backtrace: ffffffff8' "$t/panic.log" ||
    fail "the deliberate fault was not reported" panic
boot init -m 512M -smp 1 -append "init=glibc exit"
[ "$status" -eq 7 ] || fail "init=glibc" init
echo "PASS"
