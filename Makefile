CC ?= cc

# _POSIX_C_SOURCE (and _XOPEN_SOURCE for realpath) must precede every
# system header: without them the prototypes for positional
# locking/reading may not be declared, and an implicit declaration
# would silently truncate 64-bit results.
# _FILE_OFFSET_BITS gives 64-bit offsets on 32-bit hosts.
BASEFLAGS := -std=c11 -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 -D_FILE_OFFSET_BITS=64
WARNFLAGS := -Wall -Wextra -Wshadow -Wsign-compare -Werror=implicit-function-declaration
RELEASEFLAGS := $(BASEFLAGS) $(WARNFLAGS) -O2 -g
TESTFLAGS := $(BASEFLAGS) $(WARNFLAGS) -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all

ifeq ($(STATIC),1)
LDFLAGS += -static
endif

all: log2

log2: log2.c
	$(CC) $(RELEASEFLAGS) $(LDFLAGS) -o $@ log2.c

build/log2-test: tests/test_log2.c log2.c
	mkdir -p build
	$(CC) $(TESTFLAGS) -o $@ tests/test_log2.c

check-primitives:
	sh tools/check_primitives.sh log2.c

test: log2 build/log2-test check-primitives
	./build/log2-test ./log2

# One-off review pass: integer-width bugs are this program's natural
# failure mode, so surface every conversion the compiler can spot.
conversion:
	mkdir -p build
	$(CC) $(BASEFLAGS) $(WARNFLAGS) -O2 -Wconversion -o build/log2-conversion log2.c

clean:
	rm -rf build log2

.PHONY: all test check-primitives conversion clean
