#!/bin/sh
# run.sh MICROEMU MICROS_DIR: boots micros (built in MICROS_DIR/build) four times. Its self tests, with four
# processors and the test disk: status 0 and "tests: all passed"; one of its programs reads the terminal, and each time
# it asks, this types at the guest's serial port. A fault on purpose: status 1 and a report with a backtrace. A program
# from its initrd as init: the program's own exit status, 7. And a volume that files are written to and removed from: what
# they had is free again in the disk's file too (TRIM), and what is left is right. The processors are KVM's where there is /dev/kvm, else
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
mfs=$2/tools/mfs.py
if [ -f "$mfs" ] && grep -aq '\] nvme0n1: .*, trim$' "$t/test.log"; then # (a micros that does; on the desk machine, as that can be turned off, which is when the last of it is trimmed)
    { for i in 1 2 3 4 5 6 7 8 9; do echo "replace f$i 1000000 $i"; done; for i in 1 2 3 4 5 6 7 8; do echo "unlink f$i"; done; } > "$t/steps"
    head -c 4096 /dev/zero > "$t/mark"
    python3 "$mfs" image "$t/vol.img" 32 --label test > /dev/null && python3 "$mfs" put "$t/vol.img" "$t/steps" "$t/mark" / > /dev/null || fail "making a volume" test
    boot trim -machine desk -m 512M -smp 2 -disk "$t/vol.img" -append "init=crash poweroff"
    [ "$status" -eq 0 ] && grep -aq '^crash: 17 steps done$' "$t/trim.log" && ! grep -aq '^microemu: nvme' "$t/trim.log" && python3 "$mfs" check "$t/vol.img" || fail "the volume" trim
    python3 "$mfs" get "$t/vol.img" /f9 "$t/f9" > /dev/null
    python3 -c 'import sys; sys.exit(open(sys.argv[1], "rb").read() != bytes((i + 9) * 2654435761 % 2**32 >> 13 & 255 for i in range(1000000)))' "$t/f9" || fail "the file that was left is not as it was written" trim
    kib=$(du -k "$t/vol.img" | cut -f1)
    [ "$kib" -lt 3000 ] || fail "one file of 1000 KB is left, and the disk's file has $kib KiB" trim
    echo "trim: the disk's file has $kib KiB"
fi
echo "PASS"
