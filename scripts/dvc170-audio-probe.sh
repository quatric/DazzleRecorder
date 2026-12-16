#!/bin/sh
# Quick audio probe of a silver Dazzle DVC170: only the encoder's GPIO pin tests (DIAG_AUDIO=1 DIAG_AUDIO_QUICK=1), about 2 minutes.
# Play sound into the DVC170's audio jacks first (the VCR's red/white outputs, tape playing, volume up) and keep it playing.
#   dvc170-audio-probe.sh [path/to/go7007-diag]
# Results: /tmp/dvc170/dvc170-audio.tgz. If the device was left stuck by an earlier run (boot: Operation timed out), unplug it for 5 seconds first.
diag=${1:-/tmp/go7007-diag}
work=/tmp/dvc170
mkdir -p "$work" && cd "$work" || exit 2
rm -f go7007-audio-report.txt dvc170-audio.tgz
chmod +x "$diag" 2>/dev/null
DIAG_AUDIO=1 DIAG_AUDIO_QUICK=1 "$diag" 10 go7007-audio-report.txt
rc=$?
tar czf dvc170-audio.tgz go7007-audio-report.txt 2>/dev/null
echo
echo "exit code $rc; results in $work/dvc170-audio.tgz:"
ls -l "$work"/dvc170-audio.tgz 2>/dev/null
exit $rc
