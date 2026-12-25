#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# RT5616 codec mixer routing and external speaker amplifier unmute for crown.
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

# Route RT5616 DAC1 -> Stereo DAC MIX -> LOUT (external amp) and HPO (headphone jack).
cset 'DAC1 Playback Volume' '175,175'
cset 'Stereo DAC MIXL DAC L1 Switch' 'on'
cset 'Stereo DAC MIXR DAC R1 Switch' 'on'
cset 'LOUT MIX DAC L1 Switch' 'on'
cset 'LOUT MIX DAC R1 Switch' 'on'
cset 'OUT Playback Switch' 'on,on'
cset 'OUT Channel Switch' 'on,on'
cset 'OUT Playback Volume' '31,31'
cset 'HPO MIX DAC1 Switch' 'on'
cset 'HP Playback Switch' 'on,on'
cset 'HPVOL Playback Switch' 'on,on'
cset 'HP Playback Volume' '31,31'

# Ext_Speaker_Amp_Switch is active-low: 'On' mutes the speaker amp, 'Off' unmutes it.
h2w="0"
if [ -r /sys/class/switch/h2w/state ]; then
	h2w="$(cat /sys/class/switch/h2w/state 2>/dev/null || echo 0)"
fi

if [ "$h2w" = "1" ]; then
	cset 'Ext_Speaker_Amp_Switch' 'On'
	echo "06-crown-audio: RT5616 ready (headphones plugged, speaker amp muted)"
else
	cset 'Ext_Speaker_Amp_Switch' 'Off'
	echo "06-crown-audio: RT5616 ready (speaker amp unmuted)"
fi
exit 0
