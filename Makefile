CC       := gcc
CPPFLAGS := -Iinclude -D_GNU_SOURCE -MMD -MP $(DEFS)
# SAN comes last, so SAN=-O0 turns -O2 off
CFLAGS   := -std=c11 -Wall -Wextra -O2 -g -pthread $(SAN)
LDFLAGS  := $(SAN)
LDLIBS   := -pthread
BUILD    ?= build

# Core library: shared helpers (and the schedulers from D4 on).
CORE_SRC := $(wildcard src/common/*.c)
CORE_OBJ := $(CORE_SRC:%.c=$(BUILD)/%.o)
CORE_LIB := $(BUILD)/liblbcore.a

# lb = master, lb_worker = worker; the rest is shared with the tests.
LB_MAIN  := src/master/main.c
WK_MAIN  := src/worker/worker_main.c
LB_SRC   := $(filter-out $(LB_MAIN) $(WK_MAIN),$(wildcard src/master/*.c src/worker/*.c))
LB_OBJ   := $(LB_SRC:%.c=$(BUILD)/%.o)
MAIN_OBJ := $(LB_MAIN:%.c=$(BUILD)/%.o)
WK_OBJ   := $(WK_MAIN:%.c=$(BUILD)/%.o)

LBCTL_OBJ := $(BUILD)/tools/lbctl.o

# Stub worker (C2): attaches to the shm region and prints it; C3 execs it as the worker.
STUB_OBJ  := $(BUILD)/tools/stub_worker.o

TEST_SRC := $(wildcard tests/unit/test_*.c)
TEST_BIN := $(TEST_SRC:%.c=$(BUILD)/%)

BACKEND_SRC := $(wildcard tests/backends/*.c)
BACKEND_BIN := $(BACKEND_SRC:%.c=$(BUILD)/%)

.PHONY: all clean test asan tsan backends

# Keep test and backend objects (chained pattern rules would delete them).
.SECONDARY:

# backends: backend-urile de test (S4) sunt construite si de make simplu
all: lb lb_worker lbctl stub_worker backends

$(CORE_LIB): $(CORE_OBJ)
	ar rcs $@ $^

$(BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

# Link order: objects first, then the library, then system libraries.
lb: $(MAIN_OBJ) $(LB_OBJ) $(CORE_LIB)
	$(CC) $(LDFLAGS) $(MAIN_OBJ) $(LB_OBJ) $(CORE_LIB) $(LDLIBS) -o $@

lb_worker: $(WK_OBJ) $(LB_OBJ) $(CORE_LIB)
	$(CC) $(LDFLAGS) $(WK_OBJ) $(LB_OBJ) $(CORE_LIB) $(LDLIBS) -o $@

lbctl: $(LBCTL_OBJ) $(CORE_LIB)
	$(CC) $(LDFLAGS) $(LBCTL_OBJ) $(CORE_LIB) $(LDLIBS) -o $@

stub_worker: $(STUB_OBJ) $(CORE_LIB)
	$(CC) $(LDFLAGS) $(STUB_OBJ) $(CORE_LIB) $(LDLIBS) -o $@

# C7: experimentul cu linii amestecate, construit doar la cerere
log_race: $(BUILD)/tools/log_race.o
	$(CC) $(LDFLAGS) $< $(LDLIBS) -o $@

# D7: cum se imparte un port intre procese, la cerere
herd: $(BUILD)/tools/herd.o
	$(CC) $(LDFLAGS) $< $(LDLIBS) -o $@

$(BUILD)/tests/unit/%: $(BUILD)/tests/unit/%.o $(LB_OBJ) $(CORE_LIB)
	$(CC) $(LDFLAGS) $< $(LB_OBJ) $(CORE_LIB) $(LDLIBS) -o $@

$(BUILD)/tests/backends/%: $(BUILD)/tests/backends/%.o $(LB_OBJ) $(CORE_LIB)
	$(CC) $(LDFLAGS) $< $(LB_OBJ) $(CORE_LIB) $(LDLIBS) -o $@

# Each test is a program: exit status 0 = pass. Stop on the first failure.
test: $(TEST_BIN)
	@set -e; for t in $(TEST_BIN); do echo "RUN  $$t"; ./$$t; done; echo "all tests passed"

backends: $(BACKEND_BIN)

asan:
	$(MAKE) BUILD=build-asan SAN="-fsanitize=address,undefined -fno-omit-frame-pointer" test

# TSan nu merge impreuna cu ASan: build separat (C5, NFR-2)
tsan:
	$(MAKE) BUILD=build-tsan SAN="-fsanitize=thread" test

clean:
	rm -rf build build-asan build-tsan build-debug lb lb_worker lbctl stub_worker log_race herd

-include $(CORE_OBJ:.o=.d) $(LB_OBJ:.o=.d) $(MAIN_OBJ:.o=.d) $(WK_OBJ:.o=.d) $(LBCTL_OBJ:.o=.d) $(STUB_OBJ:.o=.d) \
         $(TEST_BIN:=.d) $(BACKEND_BIN:=.d)
