# FileDNA - ELEC462 System Programming, Team 11
#
#   make          build ./filedna
#   make test     build and run the automated C test suite
#   make clean    remove the binary and everything under build/
#
# Objects and dependency files go to build/. Each .c is compiled separately;
# -MMD -MP writes build/*.d so that editing a header rebuilds only what uses it.

CC      ?= gcc
PKG     ?= pkg-config

# Library flags come from pkg-config; the fallbacks are used only if it is missing.
CRYPTO_CFLAGS  := $(shell $(PKG) --cflags libcrypto 2>/dev/null)
CRYPTO_LIBS    := $(shell $(PKG) --libs libcrypto 2>/dev/null || echo -lcrypto)
NCURSES_CFLAGS := $(shell $(PKG) --cflags ncurses 2>/dev/null)
NCURSES_LIBS   := $(shell $(PKG) --libs ncurses 2>/dev/null || echo -lncurses)

CSTD     := -std=c11
WARN     := -Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes -Wformat=2
CFLAGS   ?= -O2 -g
CPPFLAGS += -MMD -MP
ALL_CFLAGS = $(CSTD) $(WARN) $(CFLAGS) -pthread $(CRYPTO_CFLAGS) $(NCURSES_CFLAGS)
LDLIBS   += $(CRYPTO_LIBS) $(NCURSES_LIBS) -pthread

BUILD := build
BIN   := filedna
SRC   := $(wildcard src/*.c)
OBJ   := $(SRC:src/%.c=$(BUILD)/%.o)

TEST_SRC := tests/test_filedna.c
TEST_BIN := $(BUILD)/test_filedna

.PHONY: all test clean

all: $(BIN)

$(BIN): $(OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/%.o: src/%.c | $(BUILD)
	$(CC) $(CPPFLAGS) $(ALL_CFLAGS) -c -o $@ $<

# The test runner is a separate C program; it starts ./filedna as a child
# process (fork/execv) and checks its output and exit status.
$(TEST_BIN): $(TEST_SRC) | $(BUILD)
	$(CC) $(CPPFLAGS) $(CSTD) $(WARN) $(CFLAGS) -o $@ $<

$(BUILD):
	mkdir -p $@

test: $(BIN) $(TEST_BIN)
	./$(TEST_BIN) ./$(BIN)

clean:
	rm -rf $(BUILD) $(BIN)

-include $(OBJ:.o=.d) $(TEST_BIN).d
