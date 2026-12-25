ifeq ($(origin CC),default)
CC := gcc
endif
OPT ?= -O2 -g
CSTD := -std=c11
WARN := -Wall -Wextra -Wpedantic
CPPFLAGS += -D_GNU_SOURCE -Iinclude
PTHREAD := -pthread
BASE_CFLAGS := $(CSTD) $(WARN) $(CPPFLAGS) $(OPT) $(PTHREAD)
DEBUG_FLAG := -DMYALLOC_DEBUG
SAN_FLAGS := -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all
SAN_CFLAGS := $(CSTD) $(WARN) $(CPPFLAGS) -O1 -g $(PTHREAD) $(SAN_FLAGS)
SAN_ENV := ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1

LIB := libmyalloc.a
OBJ := build/myalloc.o
DEBUG_OBJ := build/myalloc_debug.o

.PHONY: all lib test test-debug test-san bench clean

all: lib demo/myalloc_demo bench/bench tests/test_myalloc tests/test_myalloc_debug

lib: $(LIB)

build:
	mkdir -p build

$(OBJ): src/myalloc.c include/myalloc.h | build
	$(CC) $(BASE_CFLAGS) -c src/myalloc.c -o $@

$(DEBUG_OBJ): src/myalloc.c include/myalloc.h | build
	$(CC) $(BASE_CFLAGS) $(DEBUG_FLAG) -c src/myalloc.c -o $@

$(LIB): $(OBJ)
	ar rcs $@ $^

demo/myalloc_demo: demo/demo.c $(LIB)
	$(CC) $(BASE_CFLAGS) demo/demo.c $(LIB) -o $@

bench/bench: bench/bench.c $(LIB)
	$(CC) $(BASE_CFLAGS) bench/bench.c $(LIB) -o $@

tests/test_myalloc: tests/test_myalloc.c $(LIB)
	$(CC) $(BASE_CFLAGS) tests/test_myalloc.c $(LIB) -o $@

tests/test_myalloc_debug: tests/test_myalloc.c $(DEBUG_OBJ)
	$(CC) $(BASE_CFLAGS) $(DEBUG_FLAG) tests/test_myalloc.c $(DEBUG_OBJ) -o $@

tests/test_myalloc_san: tests/test_myalloc.c src/myalloc.c include/myalloc.h
	$(CC) $(SAN_CFLAGS) tests/test_myalloc.c src/myalloc.c -o $@

tests/test_myalloc_san_debug: tests/test_myalloc.c src/myalloc.c include/myalloc.h
	$(CC) $(SAN_CFLAGS) $(DEBUG_FLAG) tests/test_myalloc.c src/myalloc.c -o $@

test: tests/test_myalloc
	./tests/test_myalloc

test-debug: tests/test_myalloc_debug
	./tests/test_myalloc_debug

test-san: tests/test_myalloc_san tests/test_myalloc_san_debug
	$(SAN_ENV) ./tests/test_myalloc_san
	$(SAN_ENV) ./tests/test_myalloc_san_debug

bench: bench/bench
	./bench/bench

clean:
	rm -rf build $(LIB) demo/myalloc_demo bench/bench \
		tests/test_myalloc tests/test_myalloc_debug \
		tests/test_myalloc_san tests/test_myalloc_san_debug
