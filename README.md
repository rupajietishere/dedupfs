# dedupfs: Deduplication Filesystem in C

`dedupfs` is a custom Linux filesystem built in C (`libfuse3`) that saves massive amounts of disk space automatically.

Imagine a company that backs up its servers every night. Every backup is almost identical to yesterday's backup, except for a new date at the top and a few changed files. Saving 30 daily backups normally takes 30 times the disk space. Inspired by enterprise backup appliances like Dell PowerProtect Data Domain, `dedupfs` solves this in two steps: it skips duplicate data blocks across files, and then shrinks the remaining unique blocks before saving them to disk.

---

## How It Works

* **1. Smart File Slicing (FastCDC):** Older backup tools cut files into rigid, equal-sized blocks (like slicing bread into exact 8 KB pieces). If you add a new date header to the top of a file, everything shifts forward. Every slice looks different, and space savings drop to zero. Instead, `dedupfs` looks at the actual data inside the file and picks natural cut points based on byte patterns (keeping slices between `4 KB` and `12 KB`). Even when a file shifts at the start, `dedupfs` quickly finds the exact same cut points again.
* **2. Fingerprint Matching (SHA-256):** Each slice gets a unique digital fingerprint (a SHA-256 hash). Before saving a slice to disk, `dedupfs` checks its lookup list. If that exact fingerprint is already on disk, `dedupfs` skips writing it again and simply points the new file to the existing slice.
* **3. Shrinking Unique Slices (`LZ4` | `zlib-1` | `zlib-6`):** When a brand-new slice arrives, `dedupfs` compresses it before writing it to the backing container (`backing/container_0001.bin`). You can choose between three modes depending on whether you want maximum speed or maximum space savings:
  * **`lz4` (LZ4):** Fastest speed with very low CPU usage.
  * **`zlib1` (zlib level 1):** Good balance of speed and compression.
  * **`zlib6` (zlib level 6, default):** Shrinks data the most to save maximum disk space.
* **4. Standard Linux Mount Point:** Once mounted, `dedupfs` behaves just like any regular directory on your machine. Standard Linux commands (`cp`, `cat`, `ls`, `rm`, `sha256sum`) work without any changes, while background thread locks keep simultaneous reads and writes completely safe.
* **5. Dual-Mirror Self-Healing Metadata (`src/meta.c`):** On unmount, `dedupfs` atomically writes redundant mirrors (`backing/dedupfs.meta` and `backing/dedupfs.meta.bak`) protected by **CRC32 checksums** (`fsync` + `rename`). If primary metadata corruption is detected on mount, `dedupfs` automatically fails over to the secondary mirror, self-heals the primary file, and restores all files with zero data loss.
* **6. Container Garbage Collection (`--gc`):** Deleting files reduces chunk reference counts to zero. Running `./dedupfs --gc` runs a mark-and-sweep compactor that copies live chunks into a fresh container, updates offsets atomically, and reclaims physical disk space.

---

## System Architecture

| 1. User Space / CLI | ➔ | 2. FUSE Layer | ➔ | 3. Slice & Hash | ➔ | 4. Dedup & Compress | ➔ | 5. Disk Storage |
| :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| `cp`, `cat`, `ls`<br>`rm`, `sha256sum` | | **fuse_ops.c**<br>POSIX calls &<br>thread locks | | **chunker.c**<br>FastCDC (4-12 KB)<br>+ SHA-256 hash | | **store.c**<br>Skip duplicates +<br>LZ4 / zlib compress | | **backing/*.bin**<br>Append-only<br>container file |

* **Write Path (Left ➔ Right):** Files are sliced by content, hashed with SHA-256, deduplicated against the index, compressed, and appended to disk.
* **Read Path (Right ➔ Left):** File recipes fetch matching slices from the container, decompress them, and return the exact original bytes.

---

## Speed vs. Space Savings (LZ4 vs. zlib-1 vs. zlib-6)

We ran the exact same **30-day backup test** (354.21 MB of backups across 30 files) using all three compression options to see how they compare:

| Mode | Library | Pre-Comp (MB) | Post-Dedup (MB) | On Disk (MB) | Dedup | Local Comp | Total | Saved |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `--comp=lz4` | **LZ4** | 354.21 | 13.01 | 8.10 | 27.22x | 1.61x | **43.74x** | **97.7%** |
| `--comp=zlib1` | **zlib-1** | 354.21 | 13.01 | 6.08 | 27.22x | 2.14x | **58.21x** | **98.3%** |
| `--comp=zlib6` | **zlib-6** | 354.21 | 13.01 | 5.81 | 27.22x | 2.24x | **61.01x** | **98.4%** |

---

## 1-Month (30-Day) Daily Backup Test (`--comp=zlib6`)

To see how disk savings grow over a full month, we saved **30 daily backup files** (~11.26 MB each) into `dedupfs`. Every day had a brand-new timestamp added to the start of the file so the data shifted on every single backup:

| Day | Backup File | Logical (MB) | On Disk (MB) | Dedup | Local Comp | Total | Saved |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| Day 01 | `backup_day_01.img` | 11.26 | 5.08 | 1.00x | 2.21x | **2.22x** | **54.9%** |
| Day 02 | `backup_day_02.img` | 22.52 | 5.08 | 2.00x | 2.21x | **4.43x** | **77.4%** |
| Day 03 | `backup_day_03.img` | 33.78 | 5.09 | 3.00x | 2.21x | **6.64x** | **84.9%** |
| Day 04 | `backup_day_04.img` | 45.04 | 5.09 | 4.00x | 2.21x | **8.85x** | **88.7%** |
| Day 05 | `backup_day_05.img` | 56.30 | 5.09 | 4.99x | 2.22x | **11.05x** | **91.0%** |
| Day 06 | `backup_day_06.img` | 67.56 | 5.10 | 5.98x | 2.21x | **13.26x** | **92.5%** |
| Day 07 | `backup_day_07.img` | 78.82 | 5.10 | 6.97x | 2.22x | **15.46x** | **93.5%** |
| Day 08 | `backup_day_08.img` | 90.08 | 5.10 | 7.96x | 2.22x | **17.65x** | **94.3%** |
| Day 09 | `backup_day_09.img` | 101.34 | 5.11 | 8.95x | 2.22x | **19.85x** | **95.0%** |
| Day 10 | `backup_day_10.img` | 112.60 | 5.48 | 9.25x | 2.22x | **20.56x** | **95.1%** |
| Day 11 | `backup_day_11.img` | 123.86 | 5.48 | 10.16x | 2.22x | **22.61x** | **95.6%** |
| Day 12 | `backup_day_12.img` | 135.12 | 5.48 | 11.08x | 2.23x | **24.65x** | **95.9%** |
| Day 13 | `backup_day_13.img` | 146.38 | 5.49 | 11.99x | 2.22x | **26.69x** | **96.3%** |
| Day 14 | `backup_day_14.img` | 157.64 | 5.49 | 12.90x | 2.23x | **28.72x** | **96.5%** |
| Day 15 | `backup_day_15.img` | 168.90 | 5.49 | 13.81x | 2.23x | **30.76x** | **96.7%** |
| Day 16 | `backup_day_16.img` | 180.16 | 5.49 | 14.71x | 2.23x | **32.79x** | **97.0%** |
| Day 17 | `backup_day_17.img` | 191.42 | 5.50 | 15.62x | 2.23x | **34.82x** | **97.1%** |
| Day 18 | `backup_day_18.img` | 202.68 | 5.50 | 16.52x | 2.23x | **36.85x** | **97.3%** |
| Day 19 | `backup_day_19.img` | 213.94 | 5.50 | 17.42x | 2.23x | **38.88x** | **97.4%** |
| Day 20 | `backup_day_20.img` | 225.20 | 5.51 | 18.32x | 2.23x | **40.90x** | **97.6%** |
| Day 21 | `backup_day_21.img` | 236.46 | 5.51 | 19.22x | 2.23x | **42.92x** | **97.7%** |
| Day 22 | `backup_day_22.img` | 247.72 | 5.51 | 20.12x | 2.23x | **44.94x** | **97.8%** |
| Day 23 | `backup_day_23.img` | 258.98 | 5.52 | 21.01x | 2.23x | **46.96x** | **97.9%** |
| Day 24 | `backup_day_24.img` | 270.24 | 5.52 | 21.90x | 2.24x | **48.97x** | **98.0%** |
| Day 25 | `backup_day_25.img` | 281.50 | 5.52 | 22.79x | 2.24x | **50.98x** | **98.0%** |
| Day 26 | `backup_day_26.img` | 292.76 | 5.52 | 23.68x | 2.24x | **52.99x** | **98.1%** |
| Day 27 | `backup_day_27.img` | 304.02 | 5.53 | 24.57x | 2.24x | **55.00x** | **98.2%** |
| Day 28 | `backup_day_28.img` | 315.28 | 5.53 | 25.46x | 2.24x | **57.01x** | **98.2%** |
| Day 29 | `backup_day_29.img` | 326.54 | 5.53 | 26.34x | 2.24x | **59.01x** | **98.3%** |
| Day 30 | `backup_day_30.img` | 337.81 | 5.54 | 27.22x | 2.24x | **61.01x** | **98.4%** |

### What Happened Over the 30 Days?
* **Day 1 (First Backup):** Even with no previous backups to match against (`1.00x` dedup), `zlib-6` compression (`2.21x`) shrinks the first `11.26 MB` file down to `5.08 MB` (`54.9%` saved).
* **Day 2 (77.4% Saved):** Even with a new timestamp header shifting the file, `dedupfs` recognizes almost all the data from Day 1 and stores almost nothing new on disk (`4.43x` total reduction).
* **Day 10 (Handling an Extra Shift):** On Day 10, the header text grew by one extra character (`_10_` instead of `_9_`), shifting the file by one extra byte. `dedupfs` adjusted within `0.37 MB` and immediately kept deduplicating cleanly through Day 30.
* **Day 30 (61.01x Total Reduction / 98.4% Saved):** Out of **354.2 MB** (`354,214,341` bytes) of backups saved over the month, deduplication cut it by **27.22x** (down to `13.0 MB`), and `zlib-6` compression shrank it another **2.24x** down to just **5.8 MB** (`5,805,390` bytes) on disk.

```text
Dual-mirror metadata saved (1409 unique chunks, 30 files, 694049 bytes, CRC32=0x16543a33)

=== DEDUPFS GLOBAL COMPRESSION & THROUGHPUT STATS ===
Local Comp Algorithm   : zlib-6
Pre-Comp (Logical)     : 354214341 bytes
Post-Dedup (Unique)    : 13011468 bytes
Container Data On Disk : 5805388 bytes (61.01x data-only)
Metadata Index On Disk : 694049 bytes (4-byte chunk IDs)
Total On Disk (All)    : 6499437 bytes
Unique / Dup Chunks    : 1409 / 36742
Inline Dedup Ratio     : 27.22x
Local Comp Ratio       : 2.24x
True Total Reduction   : 54.50x (98.2% saved incl. metadata)
FUSE Ingest Throughput : 208.1 MB/s
FUSE Restore Throughput: 167.8 MB/s
=====================================================
```

**Baseline Comparison (Same 354.21 MB 30-Day Shifted Workload):**

| Tool / Method | Total On Disk | Reduction Ratio | Random File Access |
| :--- | :--- | :--- | :--- |
| **`tar + zstd` (default)** | `128.15 MB` | `2.76x` | No (monolithic archive) |
| **`restic` (CDC + zstd)** | `10.05 MB` | `35.25x` | Snapshot mount / restore |
| **`tar + zstd --long=27`** | `6.61 MB` | `53.59x` | No (128 MB window limit) |
| **`dedupfs` (data + metadata)** | **`6.50 MB`** | **`54.50x`** | **Yes (live POSIX FUSE mount)** |

---

## Build & Run

### 1. Install Required Packages (Ubuntu 24.04 / 26.04 LTS)
```bash
sudo apt update
sudo apt install -y build-essential libfuse3-dev libssl-dev zlib1g-dev liblz4-dev pkg-config gdb valgrind
```

### 2. Clone & Compile
```bash
git clone git@github.com:rupajietishere/dedupfs.git
cd dedupfs
make
```

### 3. Run the Automated 30-Day Backup Benchmark
```bash
# Runs the full 30-day shifted backup test, verifies SHA-256 integrity, and prints stats:
./scripts/benchmark_30days.sh zlib6

# Or test with LZ4 or zlib-1:
./scripts/benchmark_30days.sh lz4
./scripts/benchmark_30days.sh zlib1
```

### 4. Manual Mount & Interactive Testing
**Terminal 1 (Start the filesystem):**
```bash
mkdir -p mnt backing

# Mount with default 'zlib6' (zlib level 6) compression:
./dedupfs -f mnt

# Or select 'lz4' or 'zlib1':
./dedupfs --comp=lz4 -f mnt
./dedupfs --comp=zlib1 -f mnt
```

**Terminal 2 (Copy files, verify integrity, and unmount):**
```bash
cp /bin/ls mnt/file1
cp /bin/ls mnt/file2
sha256sum /bin/ls mnt/file1 mnt/file2

# Unmount cleanly (triggers global compression stats printout in Terminal 1):
fusermount3 -u mnt
```

### 5. Unmount/Remount Persistence & Garbage Collection (`--gc`)
```bash
# Write files, unmount (saves CRC32 metadata), and remount:
./dedupfs -f mnt &
PID=$!
sleep 0.5
cp /bin/ls mnt/day1.bin
cp /bin/bash mnt/day2.bin
fusermount3 -u mnt
wait $PID

# Remount — files and deduplication index survive intact:
./dedupfs -f mnt &
PID=$!
sleep 0.5
rm -f mnt/day1.bin
fusermount3 -u mnt
wait $PID

# Reclaim physical container space from deleted files:
./dedupfs --gc
```

**Example `--gc` Output (Reclaiming Deleted Backup Space):**
```text
Recovered persistent state: 1433 unique chunks, 1 files (CRC32 verified)
Metadata checkpoint saved (166 unique chunks, 1 files, CRC32=0x8a47c2f7)

=== DEDUPFS GARBAGE COLLECTION SUMMARY ===
Live / Dead Chunks     : 166 / 1267
Container Before GC    : 6124052 bytes
Container After GC     : 795669 bytes
Physical Space Freed   : 5328383 bytes
==========================================
```

---


### 6. Test Primary Metadata Corruption & Automatic Failover
```bash
# 1. Corrupt primary metadata by flipping 1 byte in backing/dedupfs.meta:
python3 -c '
data = bytearray(open("backing/dedupfs.meta", "rb").read())
data[-10] ^= 0xFF
open("backing/dedupfs.meta", "wb").write(data)
'

# 2. Remount — detects CRC32 mismatch, fails over to .bak, and self-heals primary:
./dedupfs -f mnt &
PID=$!
sleep 0.5
sha256sum mnt/day2.bin
fusermount3 -u mnt
wait $PID
```

**Example Dual-Mirror Failover & Self-Healing Output:**
```text
meta_load [/home/rupajiet/projects/dedupfs/backing/dedupfs.meta]: CRC32 mismatch! Expected 0x80e4a157, got 0x61a37643
Primary metadata corrupted! Attempting automatic failover to /home/rupajiet/projects/dedupfs/backing/dedupfs.meta.bak...
Self-healed primary metadata mirror (/home/rupajiet/projects/dedupfs/backing/dedupfs.meta) from backup mirror!
Recovered persistent state from BACKUP mirror: 1267 unique chunks, 1 files (CRC32 verified)
```

---

## Disclaimer & License

`dedupfs` is an independent, clean-room educational and portfolio project written from scratch using public open-source libraries (`libfuse3`, OpenSSL, `zlib`, `LZ4`) and published academic algorithms (FastCDC). It contains no proprietary code, schemas, or confidential information from any employer.

Licensed under the [MIT License](LICENSE).
