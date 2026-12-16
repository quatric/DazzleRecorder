#!/bin/sh
# Picture-quality probe for a silver Dazzle DVC170: a halo/glow around edges, grain and soft detail, with a normal moving
# picture (play a cartoon or any tape with sharp edges; do not pause it). It saves the encoder's own frames, free of any
# app processing, so they can be compared with what the app shows, and sweeps the ADV7180's luma shaping filter
# (register 0x17, the low 5 bits), which sets the sharpness/ringing of the decoded picture:
#   00 auto wide notch, 01 auto narrow notch (the apps' setting), 02-0b the S-Video-style shaping filters, 11-15 PAL/NTSC notches
#   dvc170-sharp-probe.sh [path/to/go7007-diag]        results: /tmp/dvc170/dvc170-sharp.tgz (about 4 minutes)
# If the device was left stuck by an earlier run (boot: Operation timed out), unplug it for 5 seconds first.
diag=${1:-/tmp/go7007-diag}
work=/tmp/dvc170
mkdir -p "$work" && cd "$work" || exit 2
rm -f go7007-pic-*.jpg go7007-frame*.jpg go7007-stream.bin go7007-sharp-report.txt dvc170-sharp.tgz
chmod +x "$diag" 2>/dev/null
GO7007_BITRATE=9500000 DIAG_PICTURE=1 DIAG_PICTURE_ADV="17=00;17=02;17=04;17=06;17=08;17=0a;17=11;17=13" "$diag" 10 go7007-sharp-report.txt
rc=$?
tar czf dvc170-sharp.tgz go7007-sharp-report.txt go7007-pic-*.jpg go7007-frame*.jpg 2>/dev/null
echo
echo "exit code $rc; results in $work/dvc170-sharp.tgz:"
ls -l "$work"/dvc170-sharp.tgz 2>/dev/null
exit $rc
