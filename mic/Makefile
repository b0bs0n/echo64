# SPDX-License-Identifier: GPL-2.0-only
CC ?= cc
CFLAGS ?= -O2 -g
RELEASE_CFLAGS ?= -march=armv8-a -mtune=cortex-a55 -O3 -ffunction-sections -fdata-sections
MIC_FAST_MATH ?= -fno-math-errno -fno-trapping-math -fno-signed-zeros -ffp-contract=fast -fassociative-math -freciprocal-math -Wno-stringop-overflow -Wno-stringop-overread
SAN ?= -fsanitize=address,undefined
override BASE_CFLAGS := -std=c11 -Wall -Wextra -Werror

FL_DEPS = echo_mic_flushlock.c echo_mic_flushlock.h \
          flushlock/common.h flushlock/fft.c \
          flushlock/lk_conformer.c

# Golden/oracle test binaries live in build/ (gitignored).
TB := build

# MIC_FAST_MATH carries GCC-only -Wno-stringop-* flags; let host clang ignore them.
ifneq ($(findstring clang,$(shell $(CC) --version 2>/dev/null)),)
FAST_MATH_HOST := -Wno-unknown-warning-option
endif

# echo_mic_hw.c includes <linux/input.h>; non-Linux hosts get an empty placeholder
# (the ALSA shim supplies the few evdev names it needs).
MIXER_SHIM_INC := -Itests/alsa_shim
MIXER_SHIM_DEPS := tests/alsa_shim/alsa/asoundlib.h
ifneq ($(shell uname -s),Linux)
MIXER_SHIM_INC += -I$(TB)/host_shim
MIXER_SHIM_DEPS += $(TB)/host_shim/linux/input.h
endif

FL_DEPS += flushlock/wake_batch.c
FL_REPLAY_SRC = tools/fl_replay.c echo_mic_dsp.c echo_mic_flushlock.c
FL_REPLAY_ARGS ?= $(if $(ECHO_MIC_MODEL),--model $(ECHO_MIC_MODEL))

.PHONY: all release test test-unit golden test-release-math test-e2e-release replay-raw clean

all: echo-micd echo-mic-ctl

# Only the explicit release opt-in enables extra worker threads in the daemon.
WAKE_HELPERS ?= 0
release:
	$(CC) $(BASE_CFLAGS) $(RELEASE_CFLAGS) -static -Wl,--gc-sections -Wl,-s \
		echo_mic_ctl.c -lm -o echo-mic-ctl
	$(CC) $(BASE_CFLAGS) $(RELEASE_CFLAGS) $(MIC_FAST_MATH) -DECHO_MIC_USE_ALSA -DMAX_MICS=4 \
		-DFL_WAKE_HELPERS=$(WAKE_HELPERS) -Wl,--gc-sections -Wl,-s \
		echo_micd.c echo_mic_hw.c echo_mic_dsp.c echo_mic_flushlock.c \
		-lasound -lm -lpthread -o echo-micd
	$(CC) $(BASE_CFLAGS) $(RELEASE_CFLAGS) -fPIC -DPIC -fvisibility=hidden -shared \
		-Wl,--gc-sections -Wl,-s \
		alsa_ioplug_echo_mic.c -lasound -o libasound_module_pcm_echo_mic.so

echo-micd: echo_micd.c echo_mic_hw.c echo_mic_dsp.c $(FL_DEPS) \
           echo_mic_abi.h echo_mic_ring.h echo_mic_hw.h echo_mic_dsp.h
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(SAN) -DMAX_MICS=4 echo_micd.c echo_mic_hw.c echo_mic_dsp.c echo_mic_flushlock.c -lm -lpthread -o $@

CTL_DEPS = echo_mic_ctl.c echo_mic_abi.h echo_mic_client.h echo_mic_ring.h

echo-mic-ctl: $(CTL_DEPS)
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(SAN) echo_mic_ctl.c -lm -o $@

test_echo_mic_ring: test_echo_mic_ring.c echo_mic_abi.h echo_mic_ring.h
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(SAN) test_echo_mic_ring.c -lpthread -o $@

test_echo_mic_dsp: test_echo_mic_dsp.c echo_mic_dsp.c echo_mic_dsp.h echo_mic_hw.c echo_mic_hw.h $(FL_DEPS) echo_mic_abi.h
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(SAN) -DMAX_MICS=4 \
		test_echo_mic_dsp.c echo_mic_dsp.c echo_mic_hw.c echo_mic_flushlock.c -lm -lpthread -o $@

test-unit: test_echo_mic_ring test_echo_mic_dsp $(TB)/test_w1_safety $(TB)/test_lk_conformer $(TB)/test_mixer_plan
	./test_echo_mic_ring
	./test_echo_mic_dsp
	./$(TB)/test_w1_safety
	./$(TB)/test_lk_conformer
	./$(TB)/test_mixer_plan

test: all test-unit
	python3 test_echo_mic_e2e.py

$(TB):
	mkdir -p $@

$(TB)/host_shim/linux/input.h:
	mkdir -p $(@D)
	printf '/* Host placeholder for test_mixer_plan; see tests/alsa_shim. */\n' > $@

# Deterministic golden oracle over the shipped single-threaded FlushLock TU.
$(TB)/fl_replay: $(FL_REPLAY_SRC) echo_mic_dsp.h $(FL_DEPS) echo_mic_abi.h | $(TB)
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(SAN) -DMAX_MICS=4 $(FL_REPLAY_SRC) -lm -lpthread -o $@

$(TB)/fl_replay_fast: $(FL_REPLAY_SRC) echo_mic_dsp.h $(FL_DEPS) echo_mic_abi.h | $(TB)
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(SAN) $(MIC_FAST_MATH) $(FAST_MATH_HOST) -DMAX_MICS=4 \
		$(FL_REPLAY_SRC) -lm -lpthread -o $@

$(TB)/test_echo_mic_dsp_fast: test_echo_mic_dsp.c echo_mic_dsp.c echo_mic_dsp.h echo_mic_hw.c echo_mic_hw.h $(FL_DEPS) echo_mic_abi.h | $(TB)
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(SAN) $(MIC_FAST_MATH) $(FAST_MATH_HOST) -DMAX_MICS=4 \
		test_echo_mic_dsp.c echo_mic_dsp.c echo_mic_hw.c echo_mic_flushlock.c -lm -lpthread -o $@

# Counter-wrap + .lkww fuzz/multi-slot safety test; any sanitizer report aborts.
$(TB)/test_w1_safety: tests/test_w1_safety.c $(FL_DEPS) echo_mic_abi.h | $(TB)
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(SAN) -fno-sanitize-recover=all -DMAX_MICS=4 \
		tests/test_w1_safety.c -lm -lpthread -o $@

$(TB)/test_wake_parallel: tests/test_w1_safety.c $(FL_DEPS) echo_mic_abi.h | $(TB)
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(SAN) -fno-sanitize-recover=all -DMAX_MICS=4 \
		-DFL_WAKE_HELPERS=2 $< -lm -lpthread -o $@

.PHONY: test-wake-parallel
test-wake-parallel: $(TB)/test_wake_parallel
	./$(TB)/test_wake_parallel

$(TB)/test_lk_conformer: tests/test_lk_conformer.c flushlock/lk_conformer.c flushlock/fft.c flushlock/common.h | $(TB)
	$(CC) $(BASE_CFLAGS) -Wno-unused-function $(CFLAGS) $(SAN) -fno-sanitize-recover=all \
		tests/test_lk_conformer.c -lm -o $@

$(TB)/test_mixer_plan: tests/test_mixer_plan.c echo_mic_hw.c echo_mic_hw.h echo_mic_abi.h $(MIXER_SHIM_DEPS) | $(TB)
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(SAN) -DECHO_MIC_USE_ALSA $(MIXER_SHIM_INC) tests/test_mixer_plan.c -lm -lpthread -o $@

# Release-math host binaries for the e2e test (no ALSA; never clobbers release binaries).
$(TB)/echo-micd-host-release: echo_micd.c echo_mic_hw.c echo_mic_dsp.c $(FL_DEPS) \
                              echo_mic_abi.h echo_mic_ring.h echo_mic_hw.h echo_mic_dsp.h | $(TB)
	$(CC) $(BASE_CFLAGS) $(RELEASE_CFLAGS) $(MIC_FAST_MATH) $(FAST_MATH_HOST) -DMAX_MICS=4 \
		echo_micd.c echo_mic_hw.c echo_mic_dsp.c echo_mic_flushlock.c -lm -lpthread -o $@

$(TB)/echo-mic-ctl-host-release: $(CTL_DEPS) | $(TB)
	$(CC) $(BASE_CFLAGS) $(RELEASE_CFLAGS) echo_mic_ctl.c -lm -o $@

# Two runs must be byte-identical; set GOLDEN_EXPECT=<file> (same-host baseline) to diff.
golden: $(TB)/fl_replay $(TB)/test_mixer_plan
	./$(TB)/fl_replay $(FL_REPLAY_ARGS) > $(TB)/fl_replay.run1
	./$(TB)/fl_replay $(FL_REPLAY_ARGS) > $(TB)/fl_replay.run2
	cmp $(TB)/fl_replay.run1 $(TB)/fl_replay.run2
	./$(TB)/test_mixer_plan > $(TB)/mixer_plan.out
	grep -h '^GOLDEN ' $(TB)/fl_replay.run1 $(TB)/mixer_plan.out > $(TB)/golden.txt
	cat $(TB)/golden.txt
	if [ -n "$(GOLDEN_EXPECT)" ]; then diff -u "$(GOLDEN_EXPECT)" $(TB)/golden.txt; fi

test-release-math: $(TB)/test_echo_mic_dsp_fast $(TB)/fl_replay_fast
	./$(TB)/test_echo_mic_dsp_fast
	./$(TB)/fl_replay_fast $(FL_REPLAY_ARGS) > $(TB)/fl_replay_fast.run1
	./$(TB)/fl_replay_fast $(FL_REPLAY_ARGS) > $(TB)/fl_replay_fast.run2
	cmp $(TB)/fl_replay_fast.run1 $(TB)/fl_replay_fast.run2
	grep '^GOLDEN ' $(TB)/fl_replay_fast.run1

# Replay a native recording: make replay-raw RAW=<file.s32> BOARD=cannoli|churro|crown [RAW_CH=6]
replay-raw: $(TB)/fl_replay
	./$(TB)/fl_replay --raw-s32 "$(RAW)" --board $(or $(BOARD),cannoli) --channels $(or $(RAW_CH),5) \
		$(FL_REPLAY_ARGS) $(REPLAY_ARGS)

# test_echo_mic_e2e.py runs ./echo-micd and ./echo-mic-ctl; swap in host builds and restore.
test-e2e-release: $(TB)/echo-micd-host-release $(TB)/echo-mic-ctl-host-release
	if [ -e echo-micd ]; then mv -f echo-micd $(TB)/echo-micd.saved; fi; \
	if [ -e echo-mic-ctl ]; then mv -f echo-mic-ctl $(TB)/echo-mic-ctl.saved; fi; \
	cp $(TB)/echo-micd-host-release echo-micd; \
	cp $(TB)/echo-mic-ctl-host-release echo-mic-ctl; \
	rc=0; python3 test_echo_mic_e2e.py || rc=$$?; \
	rm -f echo-micd echo-mic-ctl; \
	if [ -e $(TB)/echo-micd.saved ]; then mv -f $(TB)/echo-micd.saved echo-micd; fi; \
	if [ -e $(TB)/echo-mic-ctl.saved ]; then mv -f $(TB)/echo-mic-ctl.saved echo-mic-ctl; fi; \
	exit $$rc

clean:
	rm -rf echo-micd echo-mic-ctl libasound_module_pcm_echo_mic.so \
	       test_echo_mic_ring test_echo_mic_dsp *.dSYM build
