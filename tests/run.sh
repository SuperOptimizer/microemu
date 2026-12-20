#!/bin/sh
# run.sh MICROEMU MICROS_DIR: boots micros (built in MICROS_DIR/build) three times. Its self tests, with four
# processors and the test disk: status 0 and "tests: all passed"; one of its programs reads the terminal, and each time
# it asks, this types at the guest's serial port. A fault on purpose: status 1 and a report with a backtrace. A program
# from its initrd as init: the program's own exit status, 7. The processors are KVM's where there is /dev/kvm, else
# microemu's interpreter; EMULATE=1 asks for the interpreter anyway, JIT=1 for the interpreter with the translator.
emu=$1 m=$2/build
t=$(mktemp -d) || exit 1
trap 'rm -rf "$t"' EXIT
cp "$m/disk.img" "$t/disk.img" # the tests write to it
boot() { # NAME ARGUMENTS...: the log in $t/NAME.log, the status in $status; the guest's input is $in, or nothing
    name=$1
    shift
    "$emu" ${EMULATE:+-emulate} ${JIT:+-jit} -timeout "${TEST_TIMEOUT:-300}" -initrd "$m/initrd.tar" "$@" "$m/kernel.elf" < "${in:-/dev/null}" > "$t/$name.raw" 2>&1
    status=$?
    tr -d '\r' < "$t/$name.raw" > "$t/$name.log" # a serial port's lines end in both
}
typist() { # LOG [WHEN KEYS]...: types each KEYS into the pipe $t/keys once LOG says WHEN, and holds it open until $t/done
    log=$1
    shift
    exec 3> "$t/keys"
    while [ ! -e "$t/done" ]; do
        if [ $# -ge 2 ] && grep -aq "$1" "$log" 2> /dev/null; then
            printf "$2" >&3
            shift 2
        fi
        sleep 0.2 2> /dev/null || sleep 1
    done
}
fail() {
    echo "FAIL: $1 (status $status)"
    tail -n 30 "$t/$2.log"
    exit 1
}
mkfifo "$t/keys"
typist "$t/test.raw" 'tty: type a line' 'hello micros\n' 'tty: type keys' 'abc' 'signals: type ^C' '\003' &
in=$t/keys boot test -m 1G -smp 4 -disk "$t/disk.img" -append "test tty"
: > "$t/done"
wait
grep -a -e '\] test' -e '^glibc' -e '^tty: ok' -e '^files' -e '^procs' -e '^threads' -e '^signals: [oF]' "$t/test.log" | tail -n 30
[ "$status" -eq 0 ] && grep -aq '\] tests: all passed$' "$t/test.log" || fail "the self tests" test
for line in 'tty: ok, a line and then the keys abc$' 'files: ok$' 'procs: ok$' 'threads: ok ' 'signals: ok$' 'net: ok$'; do # what its programs say
    grep -aq "^$line" "$t/test.log" || fail "the test programs did not say \"$line\"" test
done
boot panic -m 512M -smp 2 -append "test=panic"
[ "$status" -eq 1 ] && grep -aq 'panic: page fault .* address 8$' "$t/panic.log" && grep -aq 'backtrace: ffffffff8' "$t/panic.log" ||
    fail "the deliberate fault was not reported" panic
boot init -m 512M -smp 1 -append "init=glibc exit"
[ "$status" -eq 7 ] || fail "init=glibc" init
echo "PASS"
