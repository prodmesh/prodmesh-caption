#!/bin/bash
# Builds a synthetic multi-channel "virtual soundcheck": one mono WAV per
# channel, each a different macOS voice reading different text, so every
# channel is distinguishable both by ear and by transcript.
#
# Pair with tools/soundcheck (plays these to N discrete output channels of a
# loopback device) to exercise the whole capture -> automix -> STT -> transcript
# path with no console and no audio interface.
#
#   ./tools/make-soundcheck.sh [outdir]
set -e
OUT="${1:-$(dirname "$0")/../build/soundcheck-audio}"
mkdir -p "$OUT"

# Voice, speaker name, line. Distinct voices matter: identical audio on every
# channel would hide channel-swap bugs completely.
VOICES=(
  "Daniel|Pastor|Good morning everyone, and welcome to the second service. Today we come to the letter to the Romans, chapter eight."
  "Samantha|Lectern|A reading from the letter of Paul to the church in Rome. And we know that in all things God works for the good of those who love him."
  "Karen|Worship|Please stand as we sing together. The next song is Great Is Thy Faithfulness, in the key of G."
  "Rishi|Host|Before we continue, a few announcements. The youth group meets Wednesday at seven in the fellowship hall."
  "Moira|Guest|Thank you so much for having me this morning. It is a genuine joy to be back with you all again."
  "Tessa|Kids|The children are dismissed to their classes now. Please collect them from the east door after the service."
  "Alex|Tech|Comms check, comms check. Camera two, can you give me a wider shot on the stage left riser please."
  "Fiona|Announce|Coffee and tea are served in the courtyard immediately following the service. Everyone is welcome."
)

i=1
for entry in "${VOICES[@]}"; do
    IFS='|' read -r voice name line <<< "$entry"
    f="$OUT/ch$(printf %02d $i)"
    # Fall back to the default voice if this system lacks the named one.
    if say -v "$voice" -o "$f.aiff" "$line" 2>/dev/null; then :; else
        say -o "$f.aiff" "$line"
    fi
    afconvert -f WAVE -d LEF32@48000 -c 1 "$f.aiff" "$f.wav"
    rm -f "$f.aiff"
    echo "ch$i  $name ($voice)"
    i=$((i+1))
done

echo ""
echo "Wrote $((i-1)) channel files to $OUT"
echo "Play them with:  ./build/soundcheck <deviceId> $OUT"
