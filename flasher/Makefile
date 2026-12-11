# SPDX-License-Identifier: GPL-2.0-only
CC ?= cc
ifeq ($(shell uname -s),Darwin)
  OPT_FLAGS := -std=c11 -Oz -flto -Wall -Wextra -Werror
  LDFLAGS_OS := -Wl,-dead_strip -framework CoreFoundation -framework IOKit
  STRIP_CMD := strip -x
else
  OPT_FLAGS := -std=c11 -Os -ffunction-sections -fdata-sections -Wall -Wextra -Werror
  LDFLAGS_OS := -Wl,--gc-sections -s
  STRIP_CMD ?= strip
endif
all: echo64
echo64: echo64.c echo64_boards.h
	$(CC) $(OPT_FLAGS) $(ARCH_FLAGS) $(CFLAGS) echo64.c $(LDFLAGS_OS) $(LDFLAGS) -o $@ && $(STRIP_CMD) $@
test: test_echo64 echo64
	./test_echo64
test_echo64: test_echo64.c echo64.c echo64_boards.h
	$(CC) $(OPT_FLAGS) -Wno-unused-function $(ARCH_FLAGS) $(CFLAGS) test_echo64.c $(LDFLAGS_OS) $(LDFLAGS) -o $@
clean:
	rm -f echo64 test_echo64
.PHONY: all test clean
