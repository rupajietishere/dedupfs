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

void store_print_stats(void) {
    pthread_mutex_lock(&g_fs.store_lock);
    double dedup_ratio = (g_fs.post_dedup_bytes > 0)
        ? (double)g_fs.logical_bytes_written / (double)g_fs.post_dedup_bytes
        : 1.0;
    double local_comp_ratio = (g_fs.physical_bytes_written > 0)
        ? (double)g_fs.post_dedup_bytes / (double)g_fs.physical_bytes_written
        : 1.0;
    double total_ratio = (g_fs.physical_bytes_written > 0)
        ? (double)g_fs.logical_bytes_written / (double)g_fs.physical_bytes_written
        : 1.0;
    double total_pct = (g_fs.logical_bytes_written > 0)
        ? (1.0 - ((double)g_fs.physical_bytes_written / (double)g_fs.logical_bytes_written)) * 100.0
        : 0.0;

    printf("\n=== DEDUPFS GLOBAL COMPRESSION STATS ===\n");
    printf("Local Comp Algorithm   : %s\n", comp_algo_name(g_fs.comp_mode));
    printf("Pre-Comp (Logical)     : %lu bytes\n", g_fs.logical_bytes_written);
    printf("Post-Dedup (Unique)    : %lu bytes\n", g_fs.post_dedup_bytes);
    printf("Post-Comp (On Disk)    : %lu bytes\n", g_fs.physical_bytes_written);
    printf("Unique / Dup Chunks    : %lu / %lu\n", g_fs.unique_chunks, g_fs.dedup_hits);
    printf("Inline Dedup Ratio     : %.2fx\n", dedup_ratio);
    printf("Local Comp Ratio       : %.2fx\n", local_comp_ratio);
    printf("Total Reduction Factor : %.2fx (%.1f%% saved)\n", total_ratio, total_pct);
    printf("========================================\n");
    pthread_mutex_unlock(&g_fs.store_lock);
}
