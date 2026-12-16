#!/bin/sh
# Quick, read-only I2C acknowledge map of a silver Dazzle DVC170 (DIAG_I2CMAP=1): which addresses answer, including
# write-only chips such as an audio codec. Nothing is written to any device. Takes under a minute.
#   dvc170-i2c-probe.sh [path/to/go7007-diag]
# Results: /tmp/dvc170/dvc170-i2c.tgz. If the device was left stuck by an earlier run (boot: Operation timed out),
# unplug it for 5 seconds first.
diag=${1:-/tmp/go7007-diag}
work=/tmp/dvc170
mkdir -p "$work" && cd "$work" || exit 2
rm -f go7007-i2c-report.txt dvc170-i2c.tgz
chmod +x "$diag" 2>/dev/null
DIAG_I2CMAP=1 "$diag" 1 go7007-i2c-report.txt
rc=$?
tar czf dvc170-i2c.tgz go7007-i2c-report.txt 2>/dev/null
echo
echo "exit code $rc; results in $work/dvc170-i2c.tgz:"
ls -l "$work"/dvc170-i2c.tgz 2>/dev/null
exit $rc
