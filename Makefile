# microemu. clang for now, like micros; a static binary.
#   make                    build/microemu
#   make test MICROS=DIR    boot DIR's micros kernel in it: on KVM where there is /dev/kvm, else on the interpreter
#                           (EMULATE=1: on the interpreter anyway; see tests/run.sh)
#   make insn               the interpreter against this machine's processor, instruction by instruction (tests/insn.c)
#   make nested MICROS=DIR  the KVM half without /dev/kvm, in a Linux guest under QEMU (see tests/nested.sh)
CC := clang
B  := build
CFLAGS := -std=c23 -O2 -g -Wall -Wextra -Werror -MMD -D_GNU_SOURCE -ffp-contract=off -frounding-math
SRC := $(sort $(wildcard *.c))
OBJ := $(patsubst %.c,$(B)/%.o,$(SRC))
MICROS ?= ../micros

all: $(B)/microemu
$(B)/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@
$(B)/microemu: $(OBJ)
	$(CC) -static -pthread -o $@ $(OBJ) -lm
test: $(B)/microemu
	sh tests/run.sh $(B)/microemu $(MICROS)
$(B)/insn: tests/insn.c cpu.c vec.c emu.h
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -o $@ tests/insn.c cpu.c vec.c -lm
insn: $(B)/insn
	$(B)/insn $(ROUNDS)
nested: $(B)/microemu
	sh tests/nested.sh $(B)/microemu $(MICROS)
clean:
	rm -rf $(B)
.PHONY: all test insn nested clean
-include $(OBJ:.o=.d)
