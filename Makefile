# tinygen is one translation unit: src/tinygen.c includes every other src/*.c.
#
#   make             build/tinygen.o and build/libtinygen.a
#   make test        test/run.sh (TEST_ARGS="--docker" etc. passes flags through)
#   make bench       build and run the benchmark on the host target
#   make bench-opt   compare the opt levels with gcc and clang, compile time and run time
#   make examples    build and run examples/hello.c and examples/add.c (LDFLAGS=-fuse-ld=lld picks the linker)
#   make install     install lib, header and tinygen.pc under PREFIX (honours DESTDIR)
#   make uninstall   remove what install put there
#   make clean       remove build/ (everything make, test/run.sh and the examples left there)

CC      ?= cc
CFLAGS  ?= -O2 -Wall
# optional preprocessor flags, e.g. CPPFLAGS=-DTG_CHECK_IR
CPPFLAGS ?=
# what the sources need, kept out of CFLAGS: CFLAGS=-O0 on the command line replaces CFLAGS
# whole, and a += here would be lost with it
TG_REQ  := -std=c99 -Iinclude
COMPILE  = $(CC) $(CPPFLAGS) $(CFLAGS) $(TG_REQ)
AR      ?= ar
# optional, only for linking the programs make examples builds; e.g. LDFLAGS=-fuse-ld=lld
LDFLAGS ?=
BUILD   := build
PREFIX  ?= /usr/local
LIBDIR  ?= $(PREFIX)/lib
INCDIR  ?= $(PREFIX)/include
# the version comes from the header, so tinygen.pc cannot drift from it
VERSION := $(shell sed -n 's/^\#define TYG_VERSION_MAJOR *//p;s/^\#define TYG_VERSION_MINOR *//p' include/tinygen.h | paste -sd. -)

SRCS    := $(wildcard src/*.c src/*.h) include/tinygen.h

# bench target and sizes: procedures, then data symbols; add "fast" to BENCH_ARGS for TYG_OPT_FAST
HOST := $(shell uname -s)-$(shell uname -m)
BENCH_TARGET ?= $(or $(HOST_$(HOST)),linux-x64)
HOST_Darwin-arm64  := macos-arm64
HOST_Darwin-x86_64 := macos-x64
HOST_Linux-x86_64  := linux-x64
HOST_Linux-aarch64 := linux-arm64
BENCH_ARGS   ?= 40000 50000

.PHONY: all lib test bench bench-opt examples install uninstall clean

all: lib

lib: $(BUILD)/libtinygen.a

$(BUILD)/tinygen.o: $(SRCS) | $(BUILD)
	$(COMPILE) -c src/tinygen.c -o $@

$(BUILD)/libtinygen.a: $(BUILD)/tinygen.o
	$(AR) rcs $@ $<

$(BUILD)/bench: test/bench.c $(SRCS) | $(BUILD)
	$(COMPILE) test/bench.c src/tinygen.c -o $@

$(BUILD):
	mkdir -p $@

test:
	CC="$(CC)" sh test/run.sh $(TEST_ARGS)

bench: $(BUILD)/bench
	./$(BUILD)/bench $(BUILD)/bench.o $(BENCH_TARGET) $(BENCH_ARGS)

bench-opt:
	sh test/bench_opt_run.sh

# hello_gen writes hello.o, which is linked and run; add_gen writes add.o for add_main.c
examples: $(BUILD)/libtinygen.a
	mkdir -p $(BUILD)/examples
	$(COMPILE) $(LDFLAGS) examples/hello.c $(BUILD)/libtinygen.a -o $(BUILD)/examples/hello_gen
	cd $(BUILD)/examples && ./hello_gen && $(CC) $(LDFLAGS) hello.o -o hello && ./hello
	$(COMPILE) $(LDFLAGS) examples/add.c $(BUILD)/libtinygen.a -o $(BUILD)/examples/add_gen
	$(BUILD)/examples/add_gen $(BUILD)/examples/add.o
	$(CC) $(LDFLAGS) examples/add_main.c $(BUILD)/examples/add.o -o $(BUILD)/examples/add
	$(BUILD)/examples/add

# the .pc file is written on every install, so it always carries this PREFIX; its flags are
# quoted, so a PREFIX with spaces works
install: lib
	mkdir -p "$(DESTDIR)$(LIBDIR)/pkgconfig" "$(DESTDIR)$(INCDIR)"
	cp $(BUILD)/libtinygen.a "$(DESTDIR)$(LIBDIR)/libtinygen.a"
	cp include/tinygen.h "$(DESTDIR)$(INCDIR)/tinygen.h"
	printf '%s\n' 'prefix=$(PREFIX)' 'libdir=$(LIBDIR)' 'includedir=$(INCDIR)' '' \
		'Name: tinygen' 'Description: Tiny C99 compiler backend: native objects and C99 output' \
		'Version: $(VERSION)' 'Libs: -L"$${libdir}" -ltinygen' 'Cflags: -I"$${includedir}"' \
		> "$(DESTDIR)$(LIBDIR)/pkgconfig/tinygen.pc"

uninstall:
	rm -f "$(DESTDIR)$(LIBDIR)/libtinygen.a" "$(DESTDIR)$(INCDIR)/tinygen.h" "$(DESTDIR)$(LIBDIR)/pkgconfig/tinygen.pc"

# build/ is ignored by git and holds only generated files
clean:
	rm -rf $(BUILD)
