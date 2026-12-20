# microemu. clang for now, like micros; a static binary.
#   make                    build/microemu
#   make test MICROS=DIR    boot DIR's micros kernel in it: on KVM where there is /dev/kvm, else on the interpreter
#                           (EMULATE=1: on the interpreter anyway; JIT=1: with the translator; see tests/run.sh)
#   make insn               the interpreter against this machine's processor, instruction by instruction, then the
#                           same with the translator, then the translator against the interpreter on stretches of
#                           several instructions (tests/insn.c; ROUNDS=N: of each kind)
#   make same MICROS=DIR    the translator against the interpreter on a whole run of micros (tests/same.sh;
#                           MACHINE=desk: on the desk machine)
#   make desk MICROS=DIR    micros on the desk machine, a machine in the shape of a real one (tests/desk.sh; JIT=1)
#   make net MICROS=DIR     micros on the network: the desk machine's card, a cable that is a socket (tests/net.sh)
#   make nested MICROS=DIR  the KVM half without /dev/kvm, in a Linux guest under QEMU (see tests/nested.sh)
CC := clang
B  := build
CFLAGS := -std=c23 -O2 -g -Wall -Wextra -Werror -MMD -D_GNU_SOURCE -ffp-contract=off -frounding-math
SRC := $(sort $(wildcard *.c))
OBJ := $(patsubst %.c,$(B)/%.o,$(SRC))
MICROS ?= ../micros
all: $(B)/microemu
# The translator (jit.c, -jit) makes its code with microc (github.com/SuperOptimizer/microc), compiled in from MICROC if
# it is there: its compiler's sources as one object that shows only the names jit.c uses (it has a main and a die of
# its own). Without it microemu is built all the same, and interprets.
MICROC ?= ../microc
ifneq ($(wildcard $(MICROC)/src/ir.h),)
MCC := $(B)/mcc.o
MCC_OBJ := $(patsubst $(MICROC)/src/%.c,$(B)/mcc/%.o,$(sort $(wildcard $(MICROC)/src/*.c)))
$(B)/jit.o: CFLAGS += -DJIT -I$(MICROC)/src
$(B)/mcc/%.o: $(MICROC)/src/%.c
	@mkdir -p $(@D)
	$(CC) -std=c89 -O2 -w -ffunction-sections -fdata-sections -c $< -o $@
$(MCC): $(MCC_OBJ) $(OBJ)
	ld -r -o $(B)/mcc-all.o $(MCC_OBJ)
	nm -u $(B)/jit.o | awk '{print $$2}' | sort -u > $(B)/mcc.want
	nm -g --defined-only $(filter-out $(B)/jit.o,$(OBJ)) | awk 'NF == 3 {print $$3}' | sort -u > $(B)/mcc.ours
	comm -23 $(B)/mcc.want $(B)/mcc.ours > $(B)/mcc.keep
	objcopy --keep-global-symbols=$(B)/mcc.keep $(B)/mcc-all.o $@
endif

$(B)/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@
$(B)/microemu: $(OBJ) $(MCC)
	$(CC) -static -pthread -Wl,--gc-sections -o $@ $(OBJ) $(MCC) -lm
test: $(B)/microemu
	sh tests/run.sh $(B)/microemu $(MICROS)
$(B)/insn: tests/insn.c $(B)/cpu.o $(B)/vec.o $(B)/jit.o $(MCC)
	$(CC) $(CFLAGS) -MF $(B)/insn.d -static -Wl,--gc-sections -o $@ tests/insn.c $(B)/cpu.o $(B)/vec.o $(B)/jit.o $(MCC) -lm
insn: $(B)/insn
	$(B)/insn $(ROUNDS)
	$(if $(MCC),$(B)/insn -jit $(ROUNDS))
same: $(B)/microemu
	sh tests/same.sh $(B)/microemu $(MICROS) $(MACHINE)
desk: $(B)/microemu
	sh tests/desk.sh $(B)/microemu $(MICROS)
net: $(B)/microemu
	sh tests/net.sh $(B)/microemu $(MICROS)
nested: $(B)/microemu
	sh tests/nested.sh $(B)/microemu $(MICROS)
clean:
	rm -rf $(B)
.PHONY: all test insn same desk net nested clean
-include $(OBJ:.o=.d)
