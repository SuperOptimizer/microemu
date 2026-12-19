#!/bin/sh
# nested.sh MICROEMU MICROS_DIR: tests/run.sh where there is no /dev/kvm, inside a small Linux guest whose processor
# QEMU emulates with AMD's virtualization extensions (the ones it can emulate). Slow, and only as good as that
# emulation, but every path of microemu and of KVM's interface runs. It wants, from the environment:
#   NEST_KERNEL   a Linux kernel image (a distribution's vmlinuz)
#   NEST_MODULES  that kernel's modules for KVM, uncompressed, in the order to load them
#                 (for Ubuntu's kernel: irqbypass.ko kvm.ko ccp.ko kvm-amd.ko)
#   NEST_BUSYBOX  a statically linked busybox (default: the one on PATH)
# kvm-amd is loaded with npt=0: under QEMU's emulation of nested paging a guest in real mode hangs, and real mode is
# where a PC's other processors start.
emu=$1 m=$2/build here=$(dirname "$0")
: "${NEST_KERNEL:?}" "${NEST_MODULES:?}"
bb=${NEST_BUSYBOX:-$(command -v busybox)}
t=$(mktemp -d) || exit 1
trap 'rm -rf "$t"' EXIT
r=$t/root
mkdir -p "$r/bin" "$r/mod" "$r/micros/build" "$r/tests" "$r/proc" "$r/sys" "$r/dev" "$r/tmp"
cp "$bb" "$r/bin/busybox"
cp "$emu" "$r/microemu"
cp "$m/kernel.elf" "$m/initrd.tar" "$m/disk.img" "$r/micros/build/"
cp "$here/run.sh" "$r/tests/"
{
    echo '#!/bin/busybox sh'
    echo '/bin/busybox --install -s /bin'
    echo 'mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev'
    for k in $NEST_MODULES; do
        cp "$k" "$r/mod/"
        case $k in *kvm-amd.ko) echo "insmod /mod/$(basename "$k") npt=0" ;; *) echo "insmod /mod/$(basename "$k")" ;; esac
    done
    echo "TEST_TIMEOUT=${TEST_TIMEOUT:-300} sh /tests/run.sh /microemu /micros"
    echo 'echo "nested: status $?"'
    echo 'poweroff -f'
} > "$r/init"
chmod +x "$r/init"
(cd "$r" && find . | cpio -o -H newc 2> /dev/null | gzip -1) > "$t/initramfs.gz"
timeout "${NEST_TIMEOUT:-900}" qemu-system-x86_64 -machine q35 -cpu max,+svm -smp 4 -m 3G -kernel "$NEST_KERNEL" -initrd "$t/initramfs.gz" \
    -append "console=ttyS0 panic=-1 loglevel=4" -display none -serial stdio -no-reboot 2>&1 | tr -d '\r' > "$t/log"
grep -a -e '^\[.*\] test' -e '^glibc' -e '^tty: ok' -e '^files' -e '^procs' -e '^threads' -e '^signals: [oF]' -e '^FAIL' -e '^PASS' -e '^nested' "$t/log" | tail -n 36
grep -aq '^nested: status 0$' "$t/log" && exit 0
tail -n 40 "$t/log"
exit 1
