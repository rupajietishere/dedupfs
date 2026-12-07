#!/usr/bin/env bash
set -euo pipefail

MODE="${1:-zlib6}"
MNT_DIR="mnt"
CONTAINER="backing/container_0001.bin"

rm -rf backing/*.bin backing/*.meta backing/*.tmp backing/*.bak
mkdir -p "$MNT_DIR" backing

./dedupfs --comp="$MODE" -f "$MNT_DIR" &
PID=$!
trap 'fusermount3 -u "$MNT_DIR" 2>/dev/null || true; wait $PID 2>/dev/null || true; rm -f /tmp/backup_gen.bin' EXIT
sleep 0.5

printf "\n| Day | Backup File | Logical (MB) | On Disk (MB) | Total Ratio | Saved |\n"
printf "| :--- | :--- | :--- | :--- | :--- | :--- |\n"

for day in $(seq 1 30); do
    (echo "BACKUP_GENERATION_${day}_$(date +%s%N)"; cat /bin/ls) > /tmp/backup_gen.bin
    cp /tmp/backup_gen.bin "$MNT_DIR/backup_day_${day}.img"

    LOGICAL=$(stat -c%s "$MNT_DIR"/*.img | awk '{sum+=$1} END {print sum}')
    PHYSICAL=$(stat -c%s "$CONTAINER")

    awk -v d="$day" -v l="$LOGICAL" -v p="$PHYSICAL" 'BEGIN {
        l_mb = l / (1024*1024);
        p_mb = p / (1024*1024);
        ratio = l / p;
        pct = (1 - (p / l)) * 100;
        printf "| Day %02d | `backup_day_%02d.img` | %.2f | %.2f | **%.2fx** | **%.1f%%** |\n", d, d, l_mb, p_mb, ratio, pct;
    }'
done

echo ""
sha256sum /tmp/backup_gen.bin "$MNT_DIR/backup_day_30.img"
