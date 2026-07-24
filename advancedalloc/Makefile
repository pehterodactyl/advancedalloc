# Makefile for the advanced allocator.
#
# Layout (split at Stage 13, because a shared library can't carry main()):
#   allocator.c  the allocator implementation
#   allocator.h  shared constants, struct layouts, interface
#   tests.c      main() + unit tests + randomized stress harness
#   preload.c    LD_PRELOAD shim: real malloc/free/calloc/realloc -> my_*
#
# Test targets (all build allocator.c + tests.c):
#   make            plain debug binary
#   make run        build + run it
#   make stress     + sanitizers                       <- the workhorse
#   make canary     + sanitizers + -DDEBUG_CANARY      (Stage 11)
#   make leak       + sanitizers + -DDEBUG_LEAK        (Stage 12)
#   make debug      + sanitizers + BOTH debug flags
#
# Preload target (builds allocator.c + preload.c into a .so):
#   make preload    build liballoc.so
#   LD_PRELOAD=./liballoc.so <program>
#
# CC is overridable, e.g. `make CC=gcc` or `make CC=clang`.

CC      ?= cc

# -std=c11   the allocator uses _Alignas/_Static_assert
# -Wall -Wextra  free bug-finding
# -g -O1     debug symbols; -O1 is what AddressSanitizer recommends
CFLAGS  := -std=c11 -Wall -Wextra -g -O1

# address   catches OOB/use-after-free the pattern scan can't see directly
# undefined catches misalignment, overflow, etc.
SANFLAGS := -fsanitize=address,undefined -fno-omit-frame-pointer

SRC      := allocator.c
TESTSRC  := tests.c
PRELOAD  := preload.c
HDR      := allocator.h

BIN      := allocator
SANBIN   := allocator-san
CANBIN   := allocator-canary
LEAKBIN  := allocator-leak
DBGBIN   := allocator-debug
SOLIB    := liballoc.so

.PHONY: all run stress asan canary leak debug preload clean

# ---- Plain build ----------------------------------------------------------
all: $(BIN)

$(BIN): $(SRC) $(TESTSRC) $(HDR)
	$(CC) $(CFLAGS) -o $@ $(SRC) $(TESTSRC)

run: $(BIN)
	./$(BIN)

# ---- Sanitizer build ------------------------------------------------------
$(SANBIN): $(SRC) $(TESTSRC) $(HDR)
	$(CC) $(CFLAGS) $(SANFLAGS) -o $@ $(SRC) $(TESTSRC)

asan: $(SANBIN)

stress: $(SANBIN)
	./$(SANBIN)

# ---- Canary build (Stage 11) ----------------------------------------------
$(CANBIN): $(SRC) $(TESTSRC) $(HDR)
	$(CC) $(CFLAGS) $(SANFLAGS) -DDEBUG_CANARY -o $@ $(SRC) $(TESTSRC)

canary: $(CANBIN)
	./$(CANBIN)

# ---- Leak build (Stage 12) ------------------------------------------------
$(LEAKBIN): $(SRC) $(TESTSRC) $(HDR)
	$(CC) $(CFLAGS) $(SANFLAGS) -DDEBUG_LEAK -o $@ $(SRC) $(TESTSRC)

leak: $(LEAKBIN)
	./$(LEAKBIN)

# ---- Both debug features together -----------------------------------------
# The only build where struct block carries BOTH req_size and alloc_site, which
# is why HEADER_SIZE grows to 64. #ifdef bugs can hide in this combination alone.
$(DBGBIN): $(SRC) $(TESTSRC) $(HDR)
	$(CC) $(CFLAGS) $(SANFLAGS) -DDEBUG_CANARY -DDEBUG_LEAK -o $@ $(SRC) $(TESTSRC)

debug: $(DBGBIN)
	./$(DBGBIN)

# ---- LD_PRELOAD shared library (Stage 13) ---------------------------------
# -fPIC is required for shared objects; -shared produces the .so. Note tests.c
# is deliberately excluded (no main() in a library), and we build WITHOUT the
# sanitizers: ASan installs its own malloc interceptors, which fight a preloaded
# allocator. Use the sanitizers on the test binary, not on the .so.
$(SOLIB): $(SRC) $(PRELOAD) $(HDR)
	$(CC) $(CFLAGS) -fPIC -shared -o $@ $(SRC) $(PRELOAD)

preload: $(SOLIB)

# ---- Housekeeping ---------------------------------------------------------
clean:
	rm -f $(BIN) $(SANBIN) $(CANBIN) $(LEAKBIN) $(DBGBIN) $(SOLIB)
