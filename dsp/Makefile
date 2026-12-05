CC ?= cc
CFLAGS = -std=c11 -Wall -Wextra -Werror -O2 -g

.PHONY: test clean

test: test_cannoli_dsp test_cannoli_dsp_scalar test_churro_dsp test_churro_dsp_scalar
	./test_cannoli_dsp
	./test_cannoli_dsp_scalar
	./test_churro_dsp
	./test_churro_dsp_scalar

test_cannoli_dsp: cannoli_dsp.c test_cannoli_dsp.c cannoli_dsp.h echo_dsp_ctl.h
	$(CC) $(CFLAGS) -fsanitize=address,undefined cannoli_dsp.c test_cannoli_dsp.c -lm -o $@

test_cannoli_dsp_scalar: cannoli_dsp.c test_cannoli_dsp.c cannoli_dsp.h echo_dsp_ctl.h
	$(CC) $(CFLAGS) -DCANNOLI_DSP_NO_NEON -fsanitize=address,undefined cannoli_dsp.c test_cannoli_dsp.c -lm -o $@

test_churro_dsp: churro_dsp.c test_churro_dsp.c churro_dsp.h echo_dsp_ctl.h
	$(CC) $(CFLAGS) -fsanitize=address,undefined churro_dsp.c test_churro_dsp.c -lm -o $@

test_churro_dsp_scalar: churro_dsp.c test_churro_dsp.c churro_dsp.h echo_dsp_ctl.h
	$(CC) $(CFLAGS) -DCHURRO_DSP_NO_NEON -fsanitize=address,undefined churro_dsp.c test_churro_dsp.c -lm -o $@

clean:
	rm -rf test_cannoli_dsp test_cannoli_dsp.dSYM \
	       test_cannoli_dsp_scalar test_cannoli_dsp_scalar.dSYM \
	       test_churro_dsp test_churro_dsp.dSYM \
	       test_churro_dsp_scalar test_churro_dsp_scalar.dSYM
