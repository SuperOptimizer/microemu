# microemu. clang for now, like micros; a static binary.
#   make                    build/microemu
#   make test MICROS=DIR    boot DIR's micros kernel in it (needs /dev/kvm; see tests/run.sh)
#   make nested MICROS=DIR  the same without /dev/kvm, in a Linux guest under QEMU (see tests/nested.sh)
CC := clang
B  := build
CFLAGS := -std=c23 -O2 -g -Wall -Wextra -Werror -MMD -D_GNU_SOURCE
SRC := $(sort $(wildcard *.c))
OBJ := $(patsubst %.c,$(B)/%.o,$(SRC))
MICROS ?= ../micros

all: $(B)/microemu
$(B)/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@
$(B)/microemu: $(OBJ)
	$(CC) -static -pthread -o $@ $(OBJ)
test: $(B)/microemu
	sh tests/run.sh $(B)/microemu $(MICROS)
nested: $(B)/microemu
	sh tests/nested.sh $(B)/microemu $(MICROS)
clean:
	rm -rf $(B)
.PHONY: all test nested clean
-include $(OBJ:.o=.d)
