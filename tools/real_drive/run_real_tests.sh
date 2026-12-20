#!/usr/bin/env bash
# Step 6: the real-drive half of the comparison. Runs the same three experiments as ftl_compare,
# with fio, on a mounted volume of the physical SSD, and reads the SMART log before and after.
#
#   tools/real_drive/run_real_tests.sh /Volumes/GX7100 disk5
#
# Arguments:  1) mount point of a volume ON THE SSD     2) its disk id from `diskutil list` (for SMART; optional)
# Settings (environment variables, defaults in brackets):
#   CLIFF_GB [150]        size of the long sequential write that looks for the SLC cache cliff
#   IDLE_FILL_GB [60]     data written to fill the cache before each idle test (set it above the cache size you found)
#   IDLE_PROBE_GB [10]    write measured after the idle time
#   IDLE_TIMES ["0 60 300"]  idle times in seconds
#   QD_LIST ["1 2 4 8 16 32"]  QD_RUNTIME [20] seconds each   QD_FILE_GB [4]
#   SKIP_CLIFF / SKIP_IDLE / SKIP_QD = 1 to skip a test     SMART_SUDO = 1 to run smartctl with sudo
#   OUT [results/real/<date-time>]
# Everything it writes on the SSD is a test file in the volume, deleted when the test finishes.
set -euo pipefail

VOL="${1:?usage: $0 /Volumes/NAME [diskN]}"
DISK="${2:-}"
CLIFF_GB="${CLIFF_GB:-150}"
IDLE_FILL_GB="${IDLE_FILL_GB:-60}"
IDLE_PROBE_GB="${IDLE_PROBE_GB:-10}"
IDLE_TIMES="${IDLE_TIMES:-0 60 300}"
QD_LIST="${QD_LIST:-1 2 4 8 16 32}"
QD_RUNTIME="${QD_RUNTIME:-20}"
QD_FILE_GB="${QD_FILE_GB:-4}"
DIRECT="${DIRECT:-1}"
OUT="${OUT:-results/real/$(date +%Y%m%d-%H%M%S)}"
case "$(uname)" in Darwin) ENGINE=posixaio ;; *) ENGINE=libaio ;; esac
ENGINE="${ENGINE_OVERRIDE:-$ENGINE}"

command -v fio >/dev/null || { echo "fio not found: brew install fio"; exit 1; }
[ -d "$VOL" ] && [ -w "$VOL" ] || { echo "$VOL is not a writable folder (is the SSD mounted?)"; exit 1; }
mkdir -p "$OUT"

need_gb=0   # the largest test that will actually run
[ "${SKIP_CLIFF:-0}" != 1 ] && need_gb=$CLIFF_GB
[ "${SKIP_IDLE:-0}" != 1 ] && [ $((IDLE_FILL_GB + IDLE_PROBE_GB)) -gt "$need_gb" ] && need_gb=$((IDLE_FILL_GB + IDLE_PROBE_GB))
[ "${SKIP_QD:-0}" != 1 ] && [ "$QD_FILE_GB" -gt "$need_gb" ] && need_gb=$QD_FILE_GB
free_gb=$(( $(df -k "$VOL" | awk 'NR==2 {print $4}') / 1024 / 1024 ))
echo "Free space on $VOL: ${free_gb} GB, largest test needs ${need_gb} GB"
[ "$free_gb" -gt $((need_gb + 2)) ] || { echo "Not enough free space: lower CLIFF_GB / IDLE_FILL_GB"; exit 1; }

common=(--directory="$VOL" --ioengine="$ENGINE" --direct="$DIRECT" --output-format=json)
{
  echo "date: $(date)"; echo "volume: $VOL"; echo "disk: ${DISK:-none}"; echo "fio: $(fio --version)"
  echo "engine: $ENGINE direct: $DIRECT"
  echo "CLIFF_GB=$CLIFF_GB IDLE_FILL_GB=$IDLE_FILL_GB IDLE_PROBE_GB=$IDLE_PROBE_GB IDLE_TIMES=\"$IDLE_TIMES\""
  echo "QD_LIST=\"$QD_LIST\" QD_RUNTIME=$QD_RUNTIME QD_FILE_GB=$QD_FILE_GB"
} > "$OUT/meta.txt"

smart() {   # smart <file>: save the SMART log, trying each USB-bridge type until one shows NVMe fields
  [ -n "$DISK" ] && command -v smartctl >/dev/null || { echo "  (SMART skipped: no disk id or smartctl)"; return 0; }
  local pre=""; [ "${SMART_SUDO:-0}" = 1 ] && pre="sudo"
  for t in "" sntrealtek sntasmedia sntjmicron nvme; do
    local out
    out=$($pre smartctl -a ${t:+-d $t} "/dev/$DISK" 2>&1) || true
    if grep -q "Data Units Written" <<< "$out"; then
      echo "$out" > "$1"; echo "${t:-auto}" > "$OUT/smart_type.txt"; echo "  SMART saved (-d ${t:-auto})"; return 0
    fi
  done
  echo "  SMART not readable through this enclosure (try SMART_SUDO=1)"
}

echo "== SMART before"; smart "$OUT/smart_before.txt"

if [ "${SKIP_CLIFF:-0}" != 1 ]; then
  echo "== 1/3 cliff: ${CLIFF_GB} GB sequential write, speed logged every second"
  fio --name=cliff --filename=ftlcmp_cliff.bin --rw=write --bs=1m --size="${CLIFF_GB}g" --iodepth=8 \
      --write_bw_log="$OUT/cliff" --log_avg_msec=1000 --end_fsync=1 "${common[@]}" --output="$OUT/cliff.json"
  rm -f "$VOL/ftlcmp_cliff.bin"
fi

if [ "${SKIP_IDLE:-0}" != 1 ]; then
  for t in $IDLE_TIMES; do
    echo "== 2/3 idle recovery: fill ${IDLE_FILL_GB} GB, idle ${t} s, then measure a ${IDLE_PROBE_GB} GB write"
    fio --name=fill --filename=ftlcmp_fill.bin --rw=write --bs=1m --size="${IDLE_FILL_GB}g" --iodepth=8 \
        --end_fsync=1 "${common[@]}" --output="$OUT/idle_fill_${t}.json"
    sleep "$t"
    fio --name=probe --filename=ftlcmp_probe.bin --rw=write --bs=1m --size="${IDLE_PROBE_GB}g" --iodepth=8 \
        --write_bw_log="$OUT/idle_${t}" --log_avg_msec=500 --end_fsync=1 "${common[@]}" --output="$OUT/idle_${t}.json"
    rm -f "$VOL/ftlcmp_fill.bin" "$VOL/ftlcmp_probe.bin"
  done
fi

if [ "${SKIP_QD:-0}" != 1 ]; then
  for qd in $QD_LIST; do
    echo "== 3/3 queue depth $qd: random 4 KB writes for ${QD_RUNTIME} s"
    fio --name="qd$qd" --filename=ftlcmp_qd.bin --rw=randwrite --bs=4k --size="${QD_FILE_GB}g" --iodepth="$qd" \
        --runtime="$QD_RUNTIME" --time_based --percentile_list=50:99:99.9 "${common[@]}" --output="$OUT/qd_${qd}.json"
  done
  rm -f "$VOL/ftlcmp_qd.bin"
fi

echo "== SMART after"; smart "$OUT/smart_after.txt"
echo
echo "Done. Results in $OUT"
echo "Next:  ./build/ftl_compare results/sim  &&  python3 tools/compare.py $OUT results/sim"
