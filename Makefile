CC       := clang
CFLAGS   := -O2 -Wall -Wextra -fblocks -Iinclude
LDFLAGS  := -framework CoreFoundation -framework IOSurface -framework IOKit -lm
CLI_LD   := $(LDFLAGS) -framework CoreGraphics -framework ImageIO

BUILD    := build
LIB_OBJ  := $(BUILD)/apple_msr.o
LIB_A    := $(BUILD)/libapple_msr.a
CLI_BIN  := $(BUILD)/apple-msr
TEST_BIN := $(BUILD)/test_apple_msr

.PHONY: all test bench clean

all: $(LIB_A) $(CLI_BIN) $(TEST_BIN)

$(BUILD):
	mkdir -p $(BUILD)

$(LIB_OBJ): src/apple_msr.c include/apple_msr.h | $(BUILD)
	$(CC) $(CFLAGS) -c src/apple_msr.c -o $@

$(LIB_A): $(LIB_OBJ)
	ar rcs $@ $<

$(CLI_BIN): src/cli.c $(LIB_A) include/apple_msr.h | $(BUILD)
	$(CC) $(CFLAGS) src/cli.c $(LIB_A) $(CLI_LD) -o $@

$(TEST_BIN): tests/test_apple_msr.c $(LIB_A) include/apple_msr.h | $(BUILD)
	$(CC) $(CFLAGS) tests/test_apple_msr.c $(LIB_A) $(LDFLAGS) -o $@

test: $(TEST_BIN)
	./$(TEST_BIN)

bench: $(CLI_BIN)
	./$(CLI_BIN) info
	@echo ""
	./$(CLI_BIN) bench

clean:
	rm -rf $(BUILD)
