#!/bin/sh
# Picture probes for a silver Dazzle DVC170, for running over ssh on someone else's machine.
#
#   dvc170-probe.sh [path/to/go7007-diag] [extra register variants]
#
# Replug the DVC170 first (one run per plug-in), point the camera at a still, colourful scene, then run this.
# It runs go7007-diag with the picture probes (DIAG_PICTURE=1), and packs the report and every saved frame into
# dvc170-picture.tgz in the work directory (/tmp/dvc170), ready to scp back.
#
# The optional second argument adds ADV7180 register variants, ';' between variants and ',' between writes:
#   dvc170-probe.sh /tmp/go7007-diag "04=45;0c.hi=3,17=41"
# ('0c.hi=3' replaces only the high nibble of register 0x0c.)
diag=${1:-/tmp/go7007-diag}
work=/tmp/dvc170
mkdir -p "$work" && cd "$work" || exit 2
rm -f go7007-pic-*.jpg go7007-frame.jpg go7007-stream.bin go7007-diag-report.txt dvc170-picture.tgz
chmod +x "$diag" 2>/dev/null
DIAG_PICTURE=1 DIAG_PICTURE_ADV="$2" "$diag" 10 go7007-diag-report.txt
rc=$?
tar czf dvc170-picture.tgz go7007-diag-report.txt go7007-frame.jpg go7007-pic-*.jpg 2>/dev/null
echo
echo "exit code $rc; results in $work/dvc170-picture.tgz:"
ls -l "$work"/dvc170-picture.tgz 2>/dev/null
exit $rc
