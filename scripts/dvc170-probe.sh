#!/bin/sh
# Throughput probes for a silver Dazzle DVC170, for running over ssh on someone else's machine.
#
#   dvc170-probe.sh [path/to/go7007-diag]
#
# Point the camera at anything, then run this. It runs go7007-diag with the throughput probes (DIAG_THROUGHPUT=1):
# with the encoder streaming, it measures the video endpoint's bytes/s with several ways of reading it (see section 7c
# of the report), and packs the report and the saved frame into dvc170-picture.tgz in /tmp/dvc170, ready to scp back.
# If the DVC170 was left stuck by an earlier run (boot: Operation timed out), unplug it for 5 seconds first.
diag=${1:-/tmp/go7007-diag}
work=/tmp/dvc170
mkdir -p "$work" && cd "$work" || exit 2
rm -f go7007-pic-*.jpg go7007-frame*.jpg go7007-stream.bin go7007-diag-report*.txt dvc170-picture.tgz
chmod +x "$diag" 2>/dev/null
DIAG_THROUGHPUT=1 "$diag" 10 go7007-diag-report.txt
rc=$?
tar czf dvc170-picture.tgz go7007-diag-report*.txt go7007-frame*.jpg 2>/dev/null
echo
echo "exit code $rc; results in $work/dvc170-picture.tgz:"
ls -l "$work"/dvc170-picture.tgz 2>/dev/null
exit $rc
