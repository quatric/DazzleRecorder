#!/bin/sh
# Probes for a silver Dazzle DVC170, for running over ssh on someone else's machine.
#
#   dvc170-probe.sh [path/to/go7007-diag] [extra register variants]
#
# Point the camera at a still, colourful scene, then run this. Runs without a replug between them are fine. It makes:
#   1. a full run: throughput probes (DIAG_THROUGHPUT=1) and picture probes (DIAG_PICTURE=1): the video endpoint's speed,
#      the register-write lag, and decoder register variants with colour and grain measurements
#   2. quick runs at higher MJPEG bitrates (GO7007_BITRATE) to see the quantiser, frame rate and colour
# and packs the reports and every saved frame into dvc170-picture.tgz in /tmp/dvc170, ready to scp back.
# If the DVC170 was left stuck by an earlier run (boot: Operation timed out), unplug it for 5 seconds first.
# The optional second argument adds ADV7180 register variants to run 1: ';' between variants, ',' between writes:
#   dvc170-probe.sh /tmp/go7007-diag "04=45;0c.hi=3,17=41"
diag=${1:-/tmp/go7007-diag}
work=/tmp/dvc170
mkdir -p "$work" && cd "$work" || exit 2
rm -f go7007-pic-*.jpg go7007-frame*.jpg go7007-stream.bin go7007-diag-report*.txt dvc170-picture.tgz
chmod +x "$diag" 2>/dev/null
DIAG_THROUGHPUT=1 DIAG_PICTURE=1 DIAG_PICTURE_ADV="$2" "$diag" 10 go7007-diag-report.txt
rc=$?
if [ $rc -ne 0 ]; then
	echo "the full run failed (exit $rc): unplug the DVC170 for 5 seconds and run this again; skipping the bitrate runs"
	br_list=""
else
	br_list="4000000 8000000 16000000"
fi
for br in $br_list; do
	echo
	echo "=== bitrate $br ==="
	GO7007_BITRATE=$br DIAG_PICTURE=1 DIAG_PICTURE_QUICK=1 "$diag" 10 go7007-diag-report-br$br.txt
	mv go7007-pic-00.jpg go7007-pic-br$br.jpg 2>/dev/null
	mv go7007-frame.jpg go7007-frame-br$br.jpg 2>/dev/null
done
tar czf dvc170-picture.tgz go7007-diag-report*.txt go7007-frame*.jpg go7007-pic-*.jpg 2>/dev/null
echo
echo "exit code $rc; results in $work/dvc170-picture.tgz:"
ls -l "$work"/dvc170-picture.tgz 2>/dev/null
exit $rc
