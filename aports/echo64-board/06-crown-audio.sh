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

cset() {
	if ! amixer -c 0 -q cset "name=$1" "$2" 2>/dev/null; then
		echo "06-crown-audio: failed to set '$1'='$2'" >&2
	fi
}

# Lock I2S1/I2S3 BCLK/LRCK to the same APLL2 clock domain as 24.576 MHz MCLK.
cset 'I2S1_HD_Mux' 'Low_Jitter'
cset 'I2S3_HD_Mux' 'Low_Jitter'

# Mute external Class-D amp (active-low: On = muted) while configuring mixer paths.
cset 'Ext_Speaker_Amp_Switch' 'On'

# Route RT5616 DAC1 -> Stereo DAC MIX (strict L/R stereo) -> OUT MIX -> OUTVOL/HPVOL.
# Disables direct DAC bypass switches so OUTVOL (-3.0 dB) and HPVOL control gain cleanly.
cset 'DAC MIXL INF1 Switch' 'on'
cset 'DAC MIXR INF1 Switch' 'on'
cset 'Stereo DAC MIXL DAC L1 Switch' 'on'
cset 'Stereo DAC MIXL DAC R1 Switch' 'off'
cset 'Stereo DAC MIXR DAC L1 Switch' 'off'
cset 'Stereo DAC MIXR DAC R1 Switch' 'on'

cset 'DAC1 Playback Volume' '173,173'

cset 'OUT MIXL DAC L1 Switch' 'on'
cset 'OUT MIXR DAC R1 Switch' 'on'
cset 'LOUT MIX DAC L1 Switch' 'off'
cset 'LOUT MIX DAC R1 Switch' 'off'
cset 'OUT Channel Switch' 'on,on'
cset 'OUT Playback Volume' '29,29'
cset 'OUT Playback Switch' 'on,on'

cset 'HPO MIX DAC1 Switch' 'off'
cset 'HPO MIX HPVOL Switch' 'on'
cset 'HP Playback Volume' '31,31'

# Ensure /run/echo-dsp/state exists before setting initial speaker/headphone mode.
if command -v echo-dsp-ctl >/dev/null 2>&1; then
	echo-dsp-ctl init 2>/dev/null || true
fi

h2w="0"
if [ -r /sys/class/switch/h2w/state ]; then
	h2w="$(cat /sys/class/switch/h2w/state 2>/dev/null || echo 0)"
fi

if [ "$h2w" = "1" ]; then
	cset 'LOUT MIX OUTVOL L Switch' 'off'
	cset 'LOUT MIX OUTVOL R Switch' 'off'
	cset 'HPVOL Playback Switch' 'on,on'
	cset 'HP Playback Switch' 'on,on'
	cset 'Ext_Speaker_Amp_Switch' 'On'
	if command -v echo-dsp-ctl >/dev/null 2>&1; then
		echo-dsp-ctl headphone 1 2>/dev/null || true
	fi
	echo "06-crown-audio: RT5616 ready (headphones plugged, speaker amp muted, DSP headphone mode)"
else
	cset 'HPVOL Playback Switch' 'off,off'
	cset 'HP Playback Switch' 'off,off'
	cset 'LOUT MIX OUTVOL L Switch' 'on'
	cset 'LOUT MIX OUTVOL R Switch' 'on'
	if command -v echo-dsp-ctl >/dev/null 2>&1; then
		echo-dsp-ctl headphone 0 2>/dev/null || true
	fi
	# Allow RT5616 charge pump and LOUT bias to settle before unmuting Class-D amp.
	usleep 300000 2>/dev/null || sleep 1
	cset 'Ext_Speaker_Amp_Switch' 'Off'
	echo "06-crown-audio: RT5616 ready (speaker amp unmuted, OUTVOL=-3.0dB, DAC1=-0.75dB, Low_Jitter)"
fi
exit 0
