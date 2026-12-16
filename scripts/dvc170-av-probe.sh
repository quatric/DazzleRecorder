#!/bin/sh
# Audio and S-Video probes for a silver Dazzle DVC170, for running over ssh on someone else's machine.
#
#   dvc170-av-probe.sh [path/to/go7007-diag]
#
# Before running:
#   * plug a source with sound into the DVC170's audio jacks (white/red RCA, or a phone's headphone output through an
#     RCA adapter) and keep it playing, loud and steady, for the whole run;
#   * plug a source into the S-Video jack if there is one (a camcorder or VCR). Without one, the S-Video part just
#     reports that nothing locked.
#   * the composite camera can stay connected.
# It runs go7007-diag with the S-Video probes (DIAG_SVIDEO=1) and the audio probes (DIAG_AUDIO=1): a sweep of I2S audio
# configurations and of the EZ-USB port pins, watching the audio endpoint. It takes 3 to 4 minutes. The report and
# any pictures are packed into dvc170-av.tgz in /tmp/dvc170. If the device was left stuck by an earlier run (boot:
# Operation timed out), unplug it for 5 seconds first.
diag=${1:-/tmp/go7007-diag}
work=/tmp/dvc170
mkdir -p "$work" && cd "$work" || exit 2
rm -f go7007-svid-*.jpg go7007-frame*.jpg go7007-stream.bin go7007-av-report.txt dvc170-av.tgz
chmod +x "$diag" 2>/dev/null
DIAG_SVIDEO=1 DIAG_AUDIO=1 "$diag" 10 go7007-av-report.txt
rc=$?
tar czf dvc170-av.tgz go7007-av-report.txt go7007-frame*.jpg go7007-svid-*.jpg 2>/dev/null
echo
echo "exit code $rc; results in $work/dvc170-av.tgz:"
ls -l "$work"/dvc170-av.tgz 2>/dev/null
exit $rc
