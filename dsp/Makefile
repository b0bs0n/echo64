CC ?= cc
CFLAGS ?= -O2 -g
RELEASE_CFLAGS ?= -march=armv8-a -mtune=cortex-a55 -O3 -ffunction-sections -fdata-sections
SAN ?= -fsanitize=address,undefined

# Always enforce C11 strict warnings even if the environment exports CFLAGS.
override BASE_CFLAGS := -std=c11 -Wall -Wextra -Werror
# No implicit FMA contraction: NEON and scalar paths only fuse where the source
# does explicitly, so both stay bit-identical. Not overridable from the command line.
override FP_POLICY := -ffp-contract=off

BOARDS      := cannoli churro crown
CORE        := edsp_core.c
CORE_H      := edsp_core.h echo_dsp_ctl.h
BOARD_DEF_cannoli := -DEDSP_BOARD_CANNOLI
BOARD_DEF_churro  := -DEDSP_BOARD_CHURRO
BOARD_DEF_crown   := -DEDSP_BOARD_CROWN

PLUGINS     := $(BOARDS:%=libasound_module_pcm_%_dsp.so)
TESTS       := $(foreach b,$(BOARDS),test_$(b)_dsp test_$(b)_dsp_scalar)
GOLDEN_BINS := $(foreach b,$(BOARDS),test_golden_$(b) test_golden_$(b)_scalar)

TEST_CC    = $(CC) $(BASE_CFLAGS) $(CFLAGS) $(FP_POLICY) $(SAN)
RELEASE_CC = $(CC) $(BASE_CFLAGS) $(RELEASE_CFLAGS) $(FP_POLICY)

.PHONY: all release test golden clean

all: release

release: echo-dsp-ctl echo-dsp-play echo-jackd $(PLUGINS)

echo-dsp-ctl: echo_dsp_ctl.c echo_dsp_ctl.h
	$(RELEASE_CC) -static -Wl,--gc-sections -Wl,-s echo_dsp_ctl.c -o $@

echo-jackd: echo_jackd.c echo_dsp_ctl.h
	$(RELEASE_CC) -static -Wl,--gc-sections -Wl,-s echo_jackd.c -o $@

echo-dsp-play: echo_dsp_play.c cannoli_dsp.h churro_dsp.h crown_dsp.h $(CORE_H)
	$(RELEASE_CC) -Wl,--gc-sections -Wl,-s echo_dsp_play.c -lasound -o $@

# One shared extplug source, compiled once per board (see board.h).
$(PLUGINS): libasound_module_pcm_%_dsp.so: alsa_extplug.c board.h %_dsp.c %_dsp.h $(CORE) $(CORE_H)
	$(RELEASE_CC) $(BOARD_DEF_$*) -fPIC -DPIC -fvisibility=hidden -shared -Wl,--gc-sections -Wl,-s \
		$*_dsp.c $(CORE) alsa_extplug.c -lasound -lm -o $@

test: $(TESTS)
	@set -e; for t in $(TESTS); do echo "./$$t"; ./$$t; done

$(BOARDS:%=test_%_dsp): test_%_dsp: test_%_dsp.c test_dsp_common.h %_dsp.c %_dsp.h $(CORE) $(CORE_H)
	$(TEST_CC) $*_dsp.c $(CORE) test_$*_dsp.c -lm -o $@

$(BOARDS:%=test_%_dsp_scalar): test_%_dsp_scalar: test_%_dsp.c test_dsp_common.h %_dsp.c %_dsp.h $(CORE) $(CORE_H)
	$(TEST_CC) -DEDSP_NO_NEON $*_dsp.c $(CORE) test_$*_dsp.c -lm -o $@

# Full-chain golden hashes; the NEON build must match the scalar build bit for bit.
golden: $(GOLDEN_BINS)
	@set -e; for b in $(BOARDS); do \
		v=$$(./test_golden_$$b); s=$$(./test_golden_$${b}_scalar); \
		printf '%s\n%s\n' "$$v" "$$s"; \
		printf '%s\n' "$$v" | grep -q "^GOLDEN $$b [a-z]* ALL " || { echo "golden: $$b produced no ALL line" >&2; exit 1; }; \
		if [ "$$(printf '%s\n' "$$v" | awk '{print $$1, $$2, $$4, $$5}')" != \
		     "$$(printf '%s\n' "$$s" | awk '{print $$1, $$2, $$4, $$5}')" ]; then \
			echo "golden: $$b NEON output differs from scalar" >&2; exit 1; \
		fi; \
		echo "golden: $$b NEON == scalar"; \
	done

$(BOARDS:%=test_golden_%): test_golden_%: test_golden.c board.h %_dsp.c %_dsp.h $(CORE) $(CORE_H)
	$(TEST_CC) $(BOARD_DEF_$*) $*_dsp.c $(CORE) test_golden.c -lm -o $@

$(BOARDS:%=test_golden_%_scalar): test_golden_%_scalar: test_golden.c board.h %_dsp.c %_dsp.h $(CORE) $(CORE_H)
	$(TEST_CC) $(BOARD_DEF_$*) -DEDSP_NO_NEON $*_dsp.c $(CORE) test_golden.c -lm -o $@

clean:
	rm -rf echo-dsp-ctl echo-dsp-play echo-jackd $(PLUGINS) \
	       $(TESTS) $(GOLDEN_BINS) $(addsuffix .dSYM,$(TESTS) $(GOLDEN_BINS))
