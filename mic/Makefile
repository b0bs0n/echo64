# SPDX-License-Identifier: GPL-2.0-only
CC ?= cc
CFLAGS = -std=c11 -Wall -Wextra -Werror -O2 -g
SAN = -fsanitize=address,undefined

FL_DEPS = echo_mic_flushlock.c echo_mic_flushlock.h \
          flushlock/common.h flushlock/fft.c flushlock/linalg.c flushlock/geometry.c \
          flushlock/filters.c flushlock/aec.c flushlock/wpe.c flushlock/beamformer.c \
          flushlock/mww_frontend.c flushlock/mww_tflite.c flushlock/wakeword.c \
          flushlock/pipeline.c flushlock/async_pipeline.c

.PHONY: all test clean

all: echo-micd echo-mic-ctl

echo-micd: echo_micd.c echo_mic_hw.c echo_mic_dsp.c $(FL_DEPS) \
           echo_mic_abi.h echo_mic_ring.h echo_mic_hw.h echo_mic_dsp.h
	$(CC) $(CFLAGS) $(SAN) -DMAX_MICS=3 echo_micd.c echo_mic_hw.c echo_mic_dsp.c echo_mic_flushlock.c -lm -lpthread -o $@

echo-mic-ctl: echo_mic_ctl.c echo_mic_abi.h
	$(CC) $(CFLAGS) $(SAN) echo_mic_ctl.c -lm -o $@

test_echo_mic_ring: test_echo_mic_ring.c echo_mic_abi.h echo_mic_ring.h
	$(CC) $(CFLAGS) $(SAN) test_echo_mic_ring.c -lpthread -o $@

test_echo_mic_dsp: test_echo_mic_dsp.c echo_mic_dsp.c echo_mic_dsp.h $(FL_DEPS) echo_mic_abi.h
	$(CC) $(CFLAGS) $(SAN) -DMAX_MICS=3 test_echo_mic_dsp.c echo_mic_dsp.c echo_mic_flushlock.c -lm -lpthread -o $@

test: all test_echo_mic_ring test_echo_mic_dsp
	./test_echo_mic_ring
	./test_echo_mic_dsp
	python3 test_echo_mic_e2e.py

clean:
	rm -rf echo-micd echo-mic-ctl test_echo_mic_ring test_echo_mic_dsp *.dSYM
