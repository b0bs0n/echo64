CC ?= cc
CFLAGS ?= -std=c11 -Wall -Wextra -Werror -O2 -g
RELEASE_CFLAGS ?= -mcpu=cortex-a55 -std=c11 -Wall -Wextra -Werror -O3 -ffunction-sections -fdata-sections
SAN ?= -fsanitize=address,undefined

.PHONY: all release test clean

all: release

release: echo-dsp-ctl echo-dsp-play libasound_module_pcm_cannoli_dsp.so libasound_module_pcm_churro_dsp.so

echo-dsp-ctl: echo_dsp_ctl.c echo_dsp_ctl.h
	$(CC) $(RELEASE_CFLAGS) -static -Wl,--gc-sections -Wl,-s echo_dsp_ctl.c -o $@

echo-dsp-play: echo_dsp_play.c echo_dsp_ctl.h
	$(CC) $(RELEASE_CFLAGS) -Wl,--gc-sections -Wl,-s echo_dsp_play.c -lasound -o $@

libasound_module_pcm_cannoli_dsp.so: cannoli_dsp.c alsa_extplug_cannoli.c cannoli_dsp.h echo_dsp_ctl.h
	$(CC) $(RELEASE_CFLAGS) -fPIC -DPIC -fvisibility=hidden -shared -Wl,--gc-sections -Wl,-s \
		cannoli_dsp.c alsa_extplug_cannoli.c -lasound -lm -o $@

libasound_module_pcm_churro_dsp.so: churro_dsp.c alsa_extplug_churro.c churro_dsp.h echo_dsp_ctl.h
	$(CC) $(RELEASE_CFLAGS) -fPIC -DPIC -fvisibility=hidden -shared -Wl,--gc-sections -Wl,-s \
		churro_dsp.c alsa_extplug_churro.c -lasound -lm -o $@

test: test_cannoli_dsp test_cannoli_dsp_scalar test_churro_dsp test_churro_dsp_scalar
	./test_cannoli_dsp
	./test_cannoli_dsp_scalar
	./test_churro_dsp
	./test_churro_dsp_scalar

test_cannoli_dsp: cannoli_dsp.c test_cannoli_dsp.c cannoli_dsp.h echo_dsp_ctl.h
	$(CC) $(CFLAGS) $(SAN) cannoli_dsp.c test_cannoli_dsp.c -lm -o $@

test_cannoli_dsp_scalar: cannoli_dsp.c test_cannoli_dsp.c cannoli_dsp.h echo_dsp_ctl.h
	$(CC) $(CFLAGS) $(SAN) -DCANNOLI_DSP_NO_NEON cannoli_dsp.c test_cannoli_dsp.c -lm -o $@

test_churro_dsp: churro_dsp.c test_churro_dsp.c churro_dsp.h echo_dsp_ctl.h
	$(CC) $(CFLAGS) $(SAN) churro_dsp.c test_churro_dsp.c -lm -o $@

test_churro_dsp_scalar: churro_dsp.c test_churro_dsp.c churro_dsp.h echo_dsp_ctl.h
	$(CC) $(CFLAGS) $(SAN) -DCHURRO_DSP_NO_NEON churro_dsp.c test_churro_dsp.c -lm -o $@

clean:
	rm -rf echo-dsp-ctl echo-dsp-play libasound_module_pcm_*_dsp.so \
	       test_cannoli_dsp test_cannoli_dsp.dSYM \
	       test_cannoli_dsp_scalar test_cannoli_dsp_scalar.dSYM \
	       test_churro_dsp test_churro_dsp.dSYM \
	       test_churro_dsp_scalar test_churro_dsp_scalar.dSYM
