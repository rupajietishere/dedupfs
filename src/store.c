#include <fcntl.h>
#include "dedupfs.h"
#include <zlib.h>
#include <lz4.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdio.h>

const char *comp_algo_name(comp_algo_t algo) {
    switch (algo) {
        case COMP_LZ4:    return "LZ4";
        case COMP_ZLIB1:  return "zlib-1";
        case COMP_ZLIB6:  return "zlib-6";
        default:          return "none";
    }
}

static uint32_t fp_bucket_index(const fingerprint_t *fp) {
    uint32_t hash;
    memcpy(&hash, fp->sha256, sizeof(uint32_t));
    return hash % FP_BUCKETS;
}

chunk_entry_t *store_put_chunk(const uint8_t *data, uint32_t len) {
    fingerprint_t fp;
    compute_sha256(data, len, &fp);
    uint32_t bucket = fp_bucket_index(&fp);

    pthread_mutex_lock(&g_fs.store_lock);
    g_fs.logical_bytes_written += len;

    chunk_entry_t *curr = g_fs.fp_table[bucket];
    while (curr) {
        if (curr->raw_length == len && memcmp(curr->fp.sha256, fp.sha256, HASH_LEN) == 0) {
            curr->ref_count++;
            g_fs.dedup_hits++;
            pthread_mutex_unlock(&g_fs.store_lock);
            return curr;
        }
        curr = curr->next;
    }

    const uint8_t *write_ptr = data;
    uint32_t write_len = len;
    uint8_t used_algo = COMP_NONE;
    uint8_t *comp_buf = NULL;

    if (g_fs.comp_mode == COMP_LZ4) {
        int max_dst = LZ4_compressBound((int)len);
        comp_buf = malloc((size_t)max_dst);
        if (comp_buf) {
            int csize = LZ4_compress_default((const char *)data, (char *)comp_buf, (int)len, max_dst);
            if (csize > 0 && (uint32_t)csize < len) {
                write_ptr = comp_buf;
                write_len = (uint32_t)csize;
                used_algo = COMP_LZ4;
            }
        }
    } else if (g_fs.comp_mode == COMP_ZLIB1 || g_fs.comp_mode == COMP_ZLIB6) {
        int level = (g_fs.comp_mode == COMP_ZLIB1) ? Z_BEST_SPEED : Z_DEFAULT_COMPRESSION;
        uLongf comp_bound = compressBound(len);
        comp_buf = malloc(comp_bound);
        if (comp_buf) {
            uLongf comp_len = comp_bound;
            if (compress2(comp_buf, &comp_len, data, len, level) == Z_OK && comp_len < len) {
                write_ptr = comp_buf;
                write_len = (uint32_t)comp_len;
                used_algo = (uint8_t)g_fs.comp_mode;
            }
        }
    }

    ssize_t written = pwrite(g_fs.container_fd, write_ptr, write_len, (off_t)g_fs.container_write_offset);
    free(comp_buf);

    if (written != (ssize_t)write_len) {
        pthread_mutex_unlock(&g_fs.store_lock);
        return NULL;
    }

    chunk_entry_t *entry = calloc(1, sizeof(chunk_entry_t));
    if (!entry) {
        pthread_mutex_unlock(&g_fs.store_lock);
        return NULL;
    }

    entry->fp = fp;
    entry->container_offset = g_fs.container_write_offset;
    entry->raw_length = len;
    entry->stored_length = write_len;
    entry->comp_type = used_algo;
    entry->ref_count = 1;
    entry->next = g_fs.fp_table[bucket];
    g_fs.fp_table[bucket] = entry;

    g_fs.container_write_offset += write_len;
    g_fs.post_dedup_bytes += len;
    g_fs.physical_bytes_written += write_len;
    g_fs.unique_chunks++;

    pthread_mutex_unlock(&g_fs.store_lock);
    return entry;
}

ssize_t store_read_chunk(const chunk_entry_t *entry, uint8_t *dst, size_t offset, size_t len) {
    if (offset >= entry->raw_length) return 0;
    if (offset + len > entry->raw_length) {
        len = entry->raw_length - offset;
    }

    if (entry->comp_type == COMP_NONE) {
        return pread(g_fs.container_fd, dst, len, (off_t)(entry->container_offset + offset));
    }

    uint8_t *comp_buf = malloc(entry->stored_length);
    uint8_t *raw_buf = malloc(entry->raw_length);
    if (!comp_buf || !raw_buf) {
        free(comp_buf);
        free(raw_buf);
        return -1;
    }

    ssize_t r = pread(g_fs.container_fd, comp_buf, entry->stored_length, (off_t)entry->container_offset);
    if (r != (ssize_t)entry->stored_length) {
        free(comp_buf);
        free(raw_buf);
        return -1;
    }

    if (entry->comp_type == COMP_LZ4) {
        int decomp = LZ4_decompress_safe((const char *)comp_buf, (char *)raw_buf,
                                         (int)entry->stored_length, (int)entry->raw_length);
        if (decomp != (int)entry->raw_length) {
            free(comp_buf);
            free(raw_buf);
            return -1;
        }
    } else {
        uLongf dest_len = entry->raw_length;
        if (uncompress(raw_buf, &dest_len, comp_buf, entry->stored_length) != Z_OK || dest_len != entry->raw_length) {
            free(comp_buf);
            free(raw_buf);
            return -1;
        }
    }

    memcpy(dst, raw_buf + offset, len);
    free(comp_buf);
    free(raw_buf);
    return (ssize_t)len;
}

void store_release_chunk(chunk_entry_t *entry) {
    if (!entry) return;
    pthread_mutex_lock(&g_fs.store_lock);
    if (entry->ref_count > 0) {
        entry->ref_count--;
    }
    pthread_mutex_unlock(&g_fs.store_lock);
}

void store_print_stats(uint64_t meta_bytes) {
    uint64_t total_disk = g_fs.physical_bytes_written + meta_bytes;
    double dedup_ratio = (g_fs.post_dedup_bytes > 0)
        ? (double)g_fs.logical_bytes_written / (double)g_fs.post_dedup_bytes
        : 1.0;
    double comp_ratio = (g_fs.physical_bytes_written > 0)
        ? (double)g_fs.post_dedup_bytes / (double)g_fs.physical_bytes_written
        : 1.0;
    double data_ratio = (g_fs.physical_bytes_written > 0)
        ? (double)g_fs.logical_bytes_written / (double)g_fs.physical_bytes_written
        : 1.0;
    double total_ratio = (total_disk > 0)
        ? (double)g_fs.logical_bytes_written / (double)total_disk
        : 1.0;
    double saved_pct = (g_fs.logical_bytes_written > 0)
        ? (1.0 - ((double)total_disk / (double)g_fs.logical_bytes_written)) * 100.0
        : 0.0;
    double ingest_mbps = (g_fs.ingest_ns > 0)
        ? ((double)g_fs.logical_bytes_written / (1024.0 * 1024.0)) / ((double)g_fs.ingest_ns / 1e9)
        : 0.0;
    double restore_mbps = (g_fs.restore_ns > 0)
        ? ((double)g_fs.restore_bytes / (1024.0 * 1024.0)) / ((double)g_fs.restore_ns / 1e9)
        : 0.0;

    printf("\n=== DEDUPFS GLOBAL COMPRESSION & THROUGHPUT STATS ===\n");
    printf("Local Comp Algorithm   : %s\n", comp_algo_name(g_fs.comp_mode));
    printf("Pre-Comp (Logical)     : %lu bytes\n", g_fs.logical_bytes_written);
    printf("Post-Dedup (Unique)    : %lu bytes\n", g_fs.post_dedup_bytes);
    printf("Container Data On Disk : %lu bytes (%.2fx data-only)\n", g_fs.physical_bytes_written, data_ratio);
    printf("Metadata Index On Disk : %lu bytes (4-byte chunk IDs)\n", meta_bytes);
    printf("Total On Disk (All)    : %lu bytes\n", total_disk);
    printf("Unique / Dup Chunks    : %lu / %lu\n", g_fs.unique_chunks, g_fs.dedup_hits);
    printf("Inline Dedup Ratio     : %.2fx\n", dedup_ratio);
    printf("Local Comp Ratio       : %.2fx\n", comp_ratio);
    printf("True Total Reduction   : %.2fx (%.1f%% saved incl. metadata)\n", total_ratio, saved_pct);
    if (ingest_mbps > 0.0)
        printf("FUSE Ingest Throughput : %.1f MB/s\n", ingest_mbps);
    if (restore_mbps > 0.0)
        printf("FUSE Restore Throughput: %.1f MB/s\n", restore_mbps);
    printf("=====================================================\n");
}

chunk_entry_t *store_lookup_chunk(const fingerprint_t *fp) {
    uint32_t bucket = fp_bucket_index(fp);
    chunk_entry_t *curr = g_fs.fp_table[bucket];
    while (curr) {
        if (memcmp(curr->fp.sha256, fp->sha256, HASH_LEN) == 0) {
            return curr;
        }
        curr = curr->next;
    }
    return NULL;
}

void store_insert_loaded_chunk(chunk_entry_t *entry) {
    uint32_t bucket = fp_bucket_index(&entry->fp);
    entry->next = g_fs.fp_table[bucket];
    g_fs.fp_table[bucket] = entry;
}

int store_garbage_collect(const char *container_path, const char *meta_path) {
    char tmp_container[PATH_MAX + 32];
    snprintf(tmp_container, sizeof(tmp_container), "%s.gc.tmp", container_path);

    FILE *new_fp = fopen(tmp_container, "wb");
    if (!new_fp) {
        perror("gc fopen tmp container");
        return -1;
    }

    pthread_mutex_lock(&g_fs.store_lock);

    uint64_t old_physical = g_fs.physical_bytes_written;
    uint64_t new_offset = 0;
    uint64_t live_raw_bytes = 0;
    uint64_t live_chunks = 0;
    uint64_t dead_chunks = 0;

    for (int b = 0; b < FP_BUCKETS; b++) {
        chunk_entry_t *prev = NULL;
        chunk_entry_t *curr = g_fs.fp_table[b];

        while (curr) {
            if (curr->ref_count == 0) {
                chunk_entry_t *to_free = curr;
                if (prev) {
                    prev->next = curr->next;
                } else {
                    g_fs.fp_table[b] = curr->next;
                }
                curr = curr->next;
                free(to_free);
                dead_chunks++;
                continue;
            }

            uint8_t *buf = malloc(curr->stored_length);
            if (!buf) {
                fclose(new_fp);
                unlink(tmp_container);
                pthread_mutex_unlock(&g_fs.store_lock);
                return -1;
            }

            ssize_t r = pread(g_fs.container_fd, buf, curr->stored_length, (off_t)curr->container_offset);
            if (r != (ssize_t)curr->stored_length || fwrite(buf, 1, curr->stored_length, new_fp) != curr->stored_length) {
                free(buf);
                fclose(new_fp);
                unlink(tmp_container);
                pthread_mutex_unlock(&g_fs.store_lock);
                return -1;
            }
            free(buf);

            curr->container_offset = new_offset;
            new_offset += curr->stored_length;
            live_raw_bytes += curr->raw_length;
            live_chunks++;

            prev = curr;
            curr = curr->next;
        }
    }

    fflush(new_fp);
    fsync(fileno(new_fp));
    fclose(new_fp);

    close(g_fs.container_fd);
    if (rename(tmp_container, container_path) != 0) {
        perror("gc rename container");
        pthread_mutex_unlock(&g_fs.store_lock);
        return -1;
    }

    g_fs.container_fd = open(container_path, O_CREAT | O_RDWR, 0644);
    g_fs.container_write_offset = new_offset;
    g_fs.post_dedup_bytes = live_raw_bytes;
    g_fs.physical_bytes_written = new_offset;
    g_fs.unique_chunks = live_chunks;

    uint64_t active_logical = 0;
    for (int i = 0; i < MAX_FILES; i++) {
        if (g_fs.files[i].in_use) {
            active_logical += g_fs.files[i].size;
        }
    }
    g_fs.logical_bytes_written = active_logical;

    pthread_mutex_unlock(&g_fs.store_lock);

    if (meta_save(meta_path) != 0) {
        return -1;
    }

    uint64_t reclaimed = (old_physical > new_offset) ? (old_physical - new_offset) : 0;
    printf("\n=== DEDUPFS GARBAGE COLLECTION SUMMARY ===\n");
    printf("Live / Dead Chunks     : %lu / %lu\n", live_chunks, dead_chunks);
    printf("Container Before GC    : %lu bytes\n", old_physical);
    printf("Container After GC     : %lu bytes\n", new_offset);
    printf("Physical Space Freed   : %lu bytes\n", reclaimed);
    printf("==========================================\n");
    return 0;
}
