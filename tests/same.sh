#!/bin/sh
# same.sh MICROEMU MICROS_DIR [desk]: the translator against the interpreter on a whole run. micros's self tests (built
# in MICROS_DIR/build) are run twice under -warp, where a run depends on nothing but the guest: by the interpreter, and
# with the translator in front of it. Both must end with status 0, write the same thing line for line (the kernel's
# times included) and take the same number of instructions. With "desk", on the desk machine, where the kernel reads
# clocks that are devices and has to turn the machine off itself.
emu=$1 m=$2/build
machine="-machine pc" append="test"
[ "$3" = desk ] && machine="-machine desk" append="test poweroff"
t=$(mktemp -d) || exit 1
trap 'rm -rf "$t"' EXIT
run() { # NAME OPTION: what the guest wrote in $t/NAME.log, the instructions it took in $t/NAME.count
    cp "$m/disk.img" "$t/disk.img" # the tests write to it
    "$emu" "$2" $machine -warp -count -timeout "${TEST_TIMEOUT:-300}" -m 1G -smp 4 -initrd "$m/initrd.tar" -disk "$t/disk.img" -append "$append" "$m/kernel.elf" \
        < /dev/null > "$t/$1.raw" 2>&1
    status=$?
    if grep -aq 'built without the translator' "$t/$1.raw"; then
        echo "SKIPPED: this microemu was built without the translator"
        exit 0
    fi
    grep -av '^microemu: ' "$t/$1.raw" > "$t/$1.log"
    sed -n 's/^microemu: \([0-9]*\) instructions.*/\1/p' "$t/$1.raw" > "$t/$1.count"
    grep -a '^microemu: [0-9]' "$t/$1.raw" | sed "s/^microemu:/$1:/"
    if [ "$status" -ne 0 ] || ! grep -aq '\] tests: all passed' "$t/$1.log"; then
        echo "FAIL: the $1's run of the self tests (status $status)"
        tail -n 30 "$t/$1.raw"
        exit 1
    fi
}
run interpreter -emulate
run translator -jit
if ! cmp -s "$t/interpreter.log" "$t/translator.log"; then
    echo "FAIL: the guest wrote something else with the translator"
    diff "$t/interpreter.log" "$t/translator.log" | head -n 20
    exit 1
fi
if [ "$(cat "$t/interpreter.count")" != "$(cat "$t/translator.count")" ]; then
    echo "FAIL: the guest ran $(cat "$t/interpreter.count") instructions by the interpreter, $(cat "$t/translator.count") with the translator"
    exit 1
fi
echo "PASS"
