CC ?= cc
CFLAGS ?= -O2 -g
RELEASE_CFLAGS ?= -mcpu=cortex-a55 -O3 -ffunction-sections -fdata-sections
SAN ?= -fsanitize=address,undefined

# Always enforce C11 strict warnings even if the environment exports CFLAGS.
override BASE_CFLAGS := -std=c11 -Wall -Wextra -Werror
# No implicit FMA contraction: NEON and scalar paths only fuse where the source
# does explicitly, so both stay bit-identical. Not overridable from the command line.
override FP_POLICY := -ffp-contract=off

TESTS := test_cannoli_dsp test_cannoli_dsp_scalar test_churro_dsp test_churro_dsp_scalar
GOLDEN_BINS := test_golden_cannoli test_golden_cannoli_scalar test_golden_churro test_golden_churro_scalar

.PHONY: all release test golden clean

all: release

release: echo-dsp-ctl echo-dsp-play libasound_module_pcm_cannoli_dsp.so libasound_module_pcm_churro_dsp.so

echo-dsp-ctl: echo_dsp_ctl.c echo_dsp_ctl.h
	$(CC) $(BASE_CFLAGS) $(RELEASE_CFLAGS) $(FP_POLICY) -static -Wl,--gc-sections -Wl,-s echo_dsp_ctl.c -o $@

echo-dsp-play: echo_dsp_play.c
	$(CC) $(BASE_CFLAGS) $(RELEASE_CFLAGS) $(FP_POLICY) -Wl,--gc-sections -Wl,-s echo_dsp_play.c -lasound -o $@

libasound_module_pcm_cannoli_dsp.so: cannoli_dsp.c alsa_extplug_cannoli.c cannoli_dsp.h echo_dsp_ctl.h
	$(CC) $(BASE_CFLAGS) $(RELEASE_CFLAGS) $(FP_POLICY) -fPIC -DPIC -fvisibility=hidden -shared -Wl,--gc-sections -Wl,-s \
		cannoli_dsp.c alsa_extplug_cannoli.c -lasound -lm -o $@

libasound_module_pcm_churro_dsp.so: churro_dsp.c alsa_extplug_churro.c churro_dsp.h echo_dsp_ctl.h
	$(CC) $(BASE_CFLAGS) $(RELEASE_CFLAGS) $(FP_POLICY) -fPIC -DPIC -fvisibility=hidden -shared -Wl,--gc-sections -Wl,-s \
		churro_dsp.c alsa_extplug_churro.c -lasound -lm -o $@

test: $(TESTS)
	./test_cannoli_dsp
	./test_cannoli_dsp_scalar
	./test_churro_dsp
	./test_churro_dsp_scalar

test_cannoli_dsp: cannoli_dsp.c test_cannoli_dsp.c cannoli_dsp.h echo_dsp_ctl.h
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(FP_POLICY) $(SAN) cannoli_dsp.c test_cannoli_dsp.c -lm -o $@

test_cannoli_dsp_scalar: cannoli_dsp.c test_cannoli_dsp.c cannoli_dsp.h echo_dsp_ctl.h
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(FP_POLICY) $(SAN) -DCANNOLI_DSP_NO_NEON cannoli_dsp.c test_cannoli_dsp.c -lm -o $@

test_churro_dsp: churro_dsp.c test_churro_dsp.c churro_dsp.h echo_dsp_ctl.h
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(FP_POLICY) $(SAN) churro_dsp.c test_churro_dsp.c -lm -o $@

test_churro_dsp_scalar: churro_dsp.c test_churro_dsp.c churro_dsp.h echo_dsp_ctl.h
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(FP_POLICY) $(SAN) -DCHURRO_DSP_NO_NEON churro_dsp.c test_churro_dsp.c -lm -o $@

# Full-chain golden hashes; the NEON build must match the scalar build bit for bit.
golden: $(GOLDEN_BINS)
	@set -e; for b in cannoli churro; do \
		v=$$(./test_golden_$$b); s=$$(./test_golden_$${b}_scalar); \
		printf '%s\n%s\n' "$$v" "$$s"; \
		printf '%s\n' "$$v" | grep -q "^GOLDEN $$b [a-z]* ALL " || { echo "golden: $$b produced no ALL line" >&2; exit 1; }; \
		if [ "$$(printf '%s\n' "$$v" | awk '{print $$1, $$2, $$4, $$5}')" != \
		     "$$(printf '%s\n' "$$s" | awk '{print $$1, $$2, $$4, $$5}')" ]; then \
			echo "golden: $$b NEON output differs from scalar" >&2; exit 1; \
		fi; \
		echo "golden: $$b NEON == scalar"; \
	done

test_golden_cannoli: test_golden.c cannoli_dsp.c cannoli_dsp.h echo_dsp_ctl.h
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(FP_POLICY) $(SAN) -DTEST_BOARD_CANNOLI cannoli_dsp.c test_golden.c -lm -o $@

test_golden_cannoli_scalar: test_golden.c cannoli_dsp.c cannoli_dsp.h echo_dsp_ctl.h
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(FP_POLICY) $(SAN) -DTEST_BOARD_CANNOLI -DCANNOLI_DSP_NO_NEON cannoli_dsp.c test_golden.c -lm -o $@

test_golden_churro: test_golden.c churro_dsp.c churro_dsp.h echo_dsp_ctl.h
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(FP_POLICY) $(SAN) -DTEST_BOARD_CHURRO churro_dsp.c test_golden.c -lm -o $@

test_golden_churro_scalar: test_golden.c churro_dsp.c churro_dsp.h echo_dsp_ctl.h
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(FP_POLICY) $(SAN) -DTEST_BOARD_CHURRO -DCHURRO_DSP_NO_NEON churro_dsp.c test_golden.c -lm -o $@

clean:
	rm -rf echo-dsp-ctl echo-dsp-play libasound_module_pcm_*_dsp.so \
	       $(TESTS) $(GOLDEN_BINS) $(addsuffix .dSYM,$(TESTS) $(GOLDEN_BINS))
