# Bare aarch64 probes

A program with no libc that writes to stdout with `svc` and exits. It builds with clang and links with
ld.lld, and both E2 and qemu run it, so the same source can be compared on the two implementations.

    clang --target=aarch64-linux-gnu -c -O1 -fno-stack-protector -o probe.o probe.c
    ld.lld -m aarch64linux -o probe.elf -e _start probe.o
    qemu-aarch64-static probe.elf
    E2_ROOT=/tmp/ftest ./tools/rune probe.elf

`bare-probe.c` here reproduces the layout of `Include/datetime.h` and `set_date_fields`, and its output is
identical on both - which is what ruled the storage path out for the datetime defect.

This should have been the first tool reached for. Hand-assembling encodings and reading disassembly took
many rounds; compiling the thing under test and running it takes one command, and the compiler is the
authority on what the instruction sequence actually is.
