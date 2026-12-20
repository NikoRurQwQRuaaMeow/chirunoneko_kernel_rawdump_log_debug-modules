#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# pull_rawdump.sh [partition] [out.txt]: copy what rawdump_log wrote off the phone and decode it.
#
# Reads the partition with dd (as root, via su) into /data/local/tmp, pulls the image, removes the
# temporary file again and runs rawdump_read.py on it. It only ever READS the partition; nothing is
# written to any block device.
#
#   partition  the log_part the module was loaded with (default: rawdump)
#   out.txt    where the newest whole copy goes; the ring goes to out-ring.txt (default: ./rawdump.txt)
#
# Environment:
#   ADB=...    adb to use (default: adb on PATH)
#   RD_MB=n    read only the first n MB (default: the whole partition). The module uses
#              (log_offset_kb + 3 * log_slot_kb + log_ring_kb) / 1024 MB of it; with the example
#              options in the README (4096 KB slots, 131072 KB ring) that is 140.
#   KEEP_BIN=1 keep the pulled image next to out.txt
set -eu
A=${ADB:-adb}
PART=${1:-rawdump}
OUT=${2:-./rawdump.txt}
HERE=$(cd "$(dirname "$0")" && pwd)
case $PART in
	*[!A-Za-z0-9_.-]* | "") echo "bad partition name '$PART'" >&2; exit 1 ;;
esac
case ${RD_MB:-} in
	"") COUNT= ;;
	*[!0-9]*) echo "bad RD_MB '$RD_MB'" >&2; exit 1 ;;
	*) COUNT=" count=$RD_MB" ;;
esac
TMP=$(mktemp -d)
trap 'rm -rf -- "$TMP"; "$A" shell "su -c \"rm -f /data/local/tmp/rd.bin\"" >/dev/null 2>&1 || true' EXIT

"$A" shell "su -c \"dd if=/dev/block/by-name/$PART of=/data/local/tmp/rd.bin bs=1M$COUNT && chmod 644 /data/local/tmp/rd.bin\""
"$A" pull /data/local/tmp/rd.bin "$TMP/rd.bin"
"$A" shell "su -c \"rm -f /data/local/tmp/rd.bin\""
python3 -I "$HERE/rawdump_read.py" "$TMP/rd.bin" "$OUT"
if [ "${KEEP_BIN:-0}" = 1 ]; then
	cp "$TMP/rd.bin" "${OUT%.*}.bin"
	echo "kept ${OUT%.*}.bin"
fi
