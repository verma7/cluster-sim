#!/usr/bin/env bash
# Download a slice of the Google 2011 v2 cluster trace (clusterdata-2011-2).
# Usage: download_trace.sh [DEST_DIR] [NUM_TASK_EVENT_PARTS]
#
# The full task_events table is 500 parts (~17GB compressed, 29 days).
# Each part covers roughly 80-90 minutes of trace time. The default of 10
# parts (~150MB) gives ~14 hours of workload, plenty for packing experiments.
set -euo pipefail

DEST="${1:-data}"
PARTS="${2:-10}"
BASE="https://commondatastorage.googleapis.com/clusterdata-2011-2"

mkdir -p "$DEST/machine_events" "$DEST/task_events"

echo "machine_events (1 part, ~30KB)"
curl -fSs -o "$DEST/machine_events/part-00000-of-00001.csv.gz" \
  "$BASE/machine_events/part-00000-of-00001.csv.gz"

for i in $(seq 0 $((PARTS - 1))); do
  f=$(printf "part-%05d-of-00500.csv.gz" "$i")
  echo "task_events/$f"
  curl -fSs -o "$DEST/task_events/$f" "$BASE/task_events/$f"
done

echo "done: $(du -sh "$DEST" | cut -f1) in $DEST"
