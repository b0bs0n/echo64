# SPDX-License-Identifier: GPL-2.0-only
CC ?= cc
CFLAGS ?= -std=c11 -Wall -Wextra -Werror -O2 -g
RELEASE_CFLAGS ?= -mcpu=cortex-a55 -std=c11 -Wall -Wextra -Werror -O3 -ffunction-sections -fdata-sections
MIC_FAST_MATH ?= -fno-math-errno -fno-trapping-math -fno-signed-zeros -ffp-contract=fast -fassociative-math -freciprocal-math -Wno-stringop-overflow -Wno-stringop-overread
SAN ?= -fsanitize=address,undefined

FL_DEPS = echo_mic_flushlock.c echo_mic_flushlock.h \
          flushlock/common.h flushlock/fft.c flushlock/linalg.c flushlock/geometry.c \
          flushlock/filters.c flushlock/aec.c flushlock/wpe.c flushlock/beamformer.c \
          flushlock/mww_frontend.c flushlock/mww_tflite.c flushlock/wakeword.c \
          flushlock/pipeline.c flushlock/async_pipeline.c

.PHONY: all release test clean

all: echo-micd echo-mic-ctl

release:
	$(CC) $(RELEASE_CFLAGS) -static -Wl,--gc-sections -Wl,-s \
		echo_mic_ctl.c -lm -o echo-mic-ctl
	$(CC) $(RELEASE_CFLAGS) $(MIC_FAST_MATH) -DECHO_MIC_USE_ALSA -DMAX_MICS=3 \
		-Wl,--gc-sections -Wl,-s \
		echo_micd.c echo_mic_hw.c echo_mic_dsp.c echo_mic_flushlock.c \
		-lasound -lm -lpthread -o echo-micd
	$(CC) $(RELEASE_CFLAGS) -fPIC -DPIC -fvisibility=hidden -shared \
		-Wl,--gc-sections -Wl,-s \
		alsa_ioplug_echo_mic.c -lasound -o libasound_module_pcm_echo_mic.so

echo-micd: echo_micd.c echo_mic_hw.c echo_mic_dsp.c $(FL_DEPS) \
           echo_mic_abi.h echo_mic_ring.h echo_mic_hw.h echo_mic_dsp.h
	$(CC) $(CFLAGS) $(SAN) -DMAX_MICS=3 echo_micd.c echo_mic_hw.c echo_mic_dsp.c echo_mic_flushlock.c -lm -lpthread -o $@

echo-mic-ctl: echo_mic_ctl.c echo_mic_abi.h
	$(CC) $(CFLAGS) $(SAN) echo_mic_ctl.c -lm -o $@

test_echo_mic_ring: test_echo_mic_ring.c echo_mic_abi.h echo_mic_ring.h
	$(CC) $(CFLAGS) $(SAN) test_echo_mic_ring.c -lpthread -o $@

test_echo_mic_dsp: test_echo_mic_dsp.c echo_mic_dsp.c echo_mic_dsp.h $(FL_DEPS) echo_mic_abi.h
	$(CC) $(CFLAGS) $(SAN) -DMAX_MICS=3 \
		test_echo_mic_dsp.c echo_mic_dsp.c echo_mic_flushlock.c -lm -lpthread -o $@

test: all test_echo_mic_ring test_echo_mic_dsp
	./test_echo_mic_ring
	./test_echo_mic_dsp
	python3 test_echo_mic_e2e.py

clean:
	rm -rf echo-micd echo-mic-ctl libasound_module_pcm_echo_mic.so \
	       test_echo_mic_ring test_echo_mic_dsp *.dSYM
