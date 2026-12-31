#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# RT5616 codec mixer routing, APLL2 low-jitter I2S clock sync, and speaker/HP
# gain staging for crown (Echo Show 8 1st Gen).
set -u

# Wait up to 5 seconds for the ALSA sound card to register.
i=0
while [ "$i" -lt 25 ]; do
	[ -e /proc/asound/card0 ] && break
	usleep 200000 2>/dev/null || sleep 1
	i=$((i + 1))
done

if [ ! -e /proc/asound/card0 ]; then
	echo "06-crown-audio: /proc/asound/card0 not present, skipping" >&2
	exit 0
fi

if ! command -v amixer >/dev/null 2>&1; then
	echo "06-crown-audio: amixer not found, skipping" >&2
	exit 0
fi

# Batch static RT5616 mixer setup in one amixer invocation to avoid ~25 forks during boot.
# - Lock I2S1/I2S3 BCLK/LRCK to the same APLL2 clock domain as 24.576 MHz MCLK.
# - Route DAC1 -> Stereo DAC MIX (strict L/R stereo) -> OUT MIX -> OUTVOL/HPVOL.
# - OUT Playback Switch is managed automatically by rt5616_lout_event() during playback.
amixer -c 0 -q -s <<'EOF' || echo "06-crown-audio: batched mixer setup reported an error" >&2
cset name='I2S1_HD_Mux' 'Low_Jitter'
cset name='I2S3_HD_Mux' 'Low_Jitter'
cset name='Ext_Speaker_Amp_Switch' 'On'
cset name='DAC MIXL INF1 Switch' 'on'
cset name='DAC MIXR INF1 Switch' 'on'
cset name='Stereo DAC MIXL DAC L1 Switch' 'on'
cset name='Stereo DAC MIXL DAC R1 Switch' 'off'
cset name='Stereo DAC MIXR DAC L1 Switch' 'off'
cset name='Stereo DAC MIXR DAC R1 Switch' 'on'
cset name='DAC1 Playback Volume' '173,173'
cset name='OUT MIXL DAC L1 Switch' 'on'
cset name='OUT MIXR DAC R1 Switch' 'on'
cset name='LOUT MIX DAC L1 Switch' 'off'
cset name='LOUT MIX DAC R1 Switch' 'off'
cset name='OUT Channel Switch' 'on,on'
cset name='OUT Playback Volume' '29,29'
cset name='HPO MIX DAC1 Switch' 'off'
cset name='HPO MIX HPVOL Switch' 'on'
cset name='HP Playback Volume' '31,31'
EOF

# Ensure /run/echo-dsp/state exists before echo-jackd or playback starts.
if command -v echo-dsp-ctl >/dev/null 2>&1; then
	echo-dsp-ctl init 2>/dev/null || true
fi

# When echo-jackd is installed, leave initial speaker/HP route, settle delay, and
# Ext_Speaker_Amp_Switch to echo-jackd so boot does not stall for 300 ms here.
if command -v echo-jackd >/dev/null 2>&1; then
	echo "06-crown-audio: RT5616 base mixer ready (routing delegated to echo-jackd)"
	exit 0
fi

h2w="0"
if [ -r /sys/class/switch/h2w/state ]; then
	h2w="$(cat /sys/class/switch/h2w/state 2>/dev/null || echo 0)"
fi

if [ "$h2w" = "1" ]; then
	amixer -c 0 -q -s <<'EOF' || true
cset name='LOUT MIX OUTVOL L Switch' 'off'
cset name='LOUT MIX OUTVOL R Switch' 'off'
cset name='HPVOL Playback Switch' 'on,on'
cset name='HP Playback Switch' 'on,on'
cset name='Ext_Speaker_Amp_Switch' 'On'
EOF
	if command -v echo-dsp-ctl >/dev/null 2>&1; then
		echo-dsp-ctl headphone 1 2>/dev/null || true
	fi
	echo "06-crown-audio: RT5616 ready (headphones plugged, speaker amp muted, DSP headphone mode)"
else
	amixer -c 0 -q -s <<'EOF' || true
cset name='HPVOL Playback Switch' 'off,off'
cset name='HP Playback Switch' 'off,off'
cset name='LOUT MIX OUTVOL L Switch' 'on'
cset name='LOUT MIX OUTVOL R Switch' 'on'
EOF
	if command -v echo-dsp-ctl >/dev/null 2>&1; then
		echo-dsp-ctl headphone 0 2>/dev/null || true
	fi
	# Allow RT5616 charge pump and LOUT bias to settle before unmuting Class-D amp.
	usleep 300000 2>/dev/null || sleep 1
	amixer -c 0 -q cset "name=Ext_Speaker_Amp_Switch" "Off" 2>/dev/null || true
	echo "06-crown-audio: RT5616 ready (speaker amp unmuted, OUTVOL=-3.0dB, DAC1=-0.75dB, Low_Jitter)"
fi
exit 0
