#!/bin/sh
# net.sh MICROEMU MICROS_DIR: micros (built in MICROS_DIR/build) on the network, through the RTL8126 that the desk
# machine has. The cable is a socket (-net) and tests/net.py is the machine at its other end, which says what each of
# the five boots is about. The clock is not warped: the two ends wait for each other in real time.
#   static  an address from the command line; the terminal program, typed at through the network console
#   dhcp    an address asked for, kept past its time, and a machine beyond the gateway reached
#   panic   a fault on purpose, on the plain machine with the same card: the report arrives over the network
#   tcp     a program's sockets: a stream out and back with segments lost both ways, a datagram, a refusal
#   offload the same, with the checksums and the cutting into segments left to the card
emu=$1 m=$2/build here=$(dirname "$0")
t=$(mktemp -d) || exit 1
trap 'rm -rf "$t"' EXIT
boot() { # NAME STATUS ARGUMENTS...: the peer's verdict and the emulator's status must both be right
    name=$1 want=$2
    shift 2
    python3 "$here/net.py" "$t/wire" "$name" "$t/$name.net" > "$t/$name.peer" 2>&1 &
    peer=$!
    for i in 1 2 3 4 5 6 7 8 9 10; do [ -S "$t/wire.peer" ] || sleep 0.1; done
    "$emu" ${JIT:+-jit} -timeout "${TEST_TIMEOUT:-120}" -net "$t/wire" -initrd "$m/initrd.tar" "$@" "$m/kernel.elf" < /dev/null > "$t/$name.raw" 2>&1
    status=$?
    wait $peer
    grep -a -e '\] net' -e '^net' -e '\] ping' -e '\] power' -e 'panic' "$t/$name.net" | head -n 12
    tail -n 1 "$t/$name.peer"
    if [ "$status" -ne "$want" ] || [ "$(tail -n 1 "$t/$name.peer")" != "peer: ok" ]; then
        echo "FAIL: $name (status $status, wanted $want); the end of the guest's own log:"
        tr -d '\r' < "$t/$name.raw" | tail -n 25
        exit 1
    fi
}
boot static 0 -machine desk -m 1G -smp 4 -append "ip=192.0.2.15/24 gw=192.0.2.2 netcon=192.0.2.2 init=/bin/tty poweroff"
boot dhcp 0 -machine desk -m 1G -smp 2 -button 14 -append "netcon=192.0.2.2 ping=198.51.100.9"
boot tcp 0 -machine desk -m 1G -smp 4 -append "ip=192.0.2.15/24 gw=192.0.2.2 netcon=192.0.2.2 init=/bin/net poweroff"
boot offload 0 -machine desk -m 1G -smp 4 -append "ip=192.0.2.15/24 gw=192.0.2.2 netcon=192.0.2.2 init=/bin/net offload=on poweroff"
boot panic 1 -emulate -m 512M -smp 2 -append "test=panic ip=192.0.2.15/24 netcon=192.0.2.2"
echo "PASS"
