# tinygen is one translation unit: src/tinygen.c includes every other src/*.c.
#
#   make             build/tinygen.o and build/libtinygen.a
#   make test        test/run.sh (TEST_ARGS="--docker" etc. passes flags through)
#   make bench       build and run the benchmark on the host target
#   make clean       remove what make and test/run.sh put in build/

CC      ?= cc
CFLAGS  ?= -O2 -Wall
CFLAGS  += -std=c99 -Iinclude
AR      ?= ar
BUILD   := build

SRCS    := $(wildcard src/*.c src/*.h) include/tinygen.h

# bench target and sizes: functions, then instructions per function
HOST := $(shell uname -s)-$(shell uname -m)
BENCH_TARGET ?= $(or $(HOST_$(HOST)),linux-x64)
HOST_Darwin-arm64  := macos-arm64
HOST_Darwin-x86_64 := macos-x64
HOST_Linux-x86_64  := linux-x64
HOST_Linux-aarch64 := linux-arm64
BENCH_ARGS   ?= 40000 50000

.PHONY: all lib test bench clean

all: lib

lib: $(BUILD)/libtinygen.a

$(BUILD)/tinygen.o: $(SRCS) | $(BUILD)
	$(CC) $(CFLAGS) -c src/tinygen.c -o $@

$(BUILD)/libtinygen.a: $(BUILD)/tinygen.o
	$(AR) rcs $@ $<

$(BUILD)/bench: test/bench.c $(SRCS) | $(BUILD)
	$(CC) $(CFLAGS) test/bench.c src/tinygen.c -o $@

$(BUILD):
	mkdir -p $@

test:
	CC="$(CC)" sh test/run.sh $(TEST_ARGS)

bench: $(BUILD)/bench
	./$(BUILD)/bench $(BUILD)/bench.o $(BENCH_TARGET) $(BENCH_ARGS)

clean:
	rm -rf $(BUILD)/tinygen.o $(BUILD)/libtinygen.a $(BUILD)/bench $(BUILD)/bench.o $(BUILD)/test
