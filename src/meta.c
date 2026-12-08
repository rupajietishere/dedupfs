#include "dedupfs.h"
#include <zlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <limits.h>

#define META_MAGIC   "DDUPMETA"
#define META_VERSION 2

typedef struct __attribute__((packed)) {
    char     magic[8];
    uint32_t version;
    uint32_t crc32;
    uint64_t payload_size;
    uint64_t container_write_offset;
    uint64_t logical_bytes_written;
    uint64_t post_dedup_bytes;
    uint64_t physical_bytes_written;
    uint64_t unique_chunks;
    uint64_t dedup_hits;
    uint32_t active_files;
} meta_header_t;

typedef struct __attribute__((packed)) {
    uint8_t  sha256[HASH_LEN];
    uint64_t container_offset;
    uint32_t raw_length;
    uint32_t stored_length;
    uint8_t  comp_type;
    uint32_t ref_count;
} meta_chunk_rec_t;

typedef struct __attribute__((packed)) {
    char     name[MAX_FILENAME + 1];
    uint64_t size;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    int64_t  mtime_sec;
    int64_t  mtime_nsec;
    uint32_t seg_count;
} meta_file_rec_t;

typedef struct __attribute__((packed)) {
    uint32_t chunk_id;
    uint64_t logical_offset;
    uint32_t length;
} meta_seg_rec_t;

static int write_atomic_mirror(const char *target_path, const meta_header_t *hdr, const uint8_t *payload) {
    char tmp_path[PATH_MAX + 64];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", target_path);

    FILE *fp = fopen(tmp_path, "wb");
    if (!fp) {
        perror("meta_save fopen");
        return -1;
    }

    if (fwrite(hdr, sizeof(*hdr), 1, fp) != 1) goto fail;
    if (hdr->payload_size > 0 && fwrite(payload, 1, hdr->payload_size, fp) != hdr->payload_size) goto fail;

    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);

    if (rename(tmp_path, target_path) != 0) {
        perror("meta_save rename");
        unlink(tmp_path);
        return -1;
    }
    return 0;

fail:
    fclose(fp);
    unlink(tmp_path);
    return -1;
}

int meta_save(const char *meta_path) {
    char bak_path[PATH_MAX + 64];
    snprintf(bak_path, sizeof(bak_path), "%s.bak", meta_path);

    pthread_mutex_lock(&g_fs.table_lock);
    pthread_mutex_lock(&g_fs.store_lock);

    meta_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, META_MAGIC, 8);
    hdr.version = META_VERSION;
    hdr.container_write_offset = g_fs.container_write_offset;
    hdr.logical_bytes_written  = g_fs.logical_bytes_written;
    hdr.post_dedup_bytes       = g_fs.post_dedup_bytes;
    hdr.physical_bytes_written = g_fs.physical_bytes_written;
    hdr.unique_chunks          = g_fs.unique_chunks;
    hdr.dedup_hits             = g_fs.dedup_hits;

    uint32_t active_files = 0;
    size_t total_payload = g_fs.unique_chunks * sizeof(meta_chunk_rec_t);
    for (int i = 0; i < MAX_FILES; i++) {
        if (g_fs.files[i].in_use) {
            active_files++;
            total_payload += sizeof(meta_file_rec_t) + (g_fs.files[i].seg_count * sizeof(meta_seg_rec_t));
        }
    }
    hdr.active_files = active_files;
    hdr.payload_size = total_payload;

    uint8_t *payload = (total_payload > 0) ? malloc(total_payload) : NULL;
    if (total_payload > 0 && !payload) {
        pthread_mutex_unlock(&g_fs.store_lock);
        pthread_mutex_unlock(&g_fs.table_lock);
        return -1;
    }

    size_t off = 0;
    uint32_t next_id = 0;

    for (int b = 0; b < FP_BUCKETS; b++) {
        chunk_entry_t *curr = g_fs.fp_table[b];
        while (curr) {
            curr->chunk_id = next_id++;
            meta_chunk_rec_t crec;
            memcpy(crec.sha256, curr->fp.sha256, HASH_LEN);
            crec.container_offset = curr->container_offset;
            crec.raw_length       = curr->raw_length;
            crec.stored_length    = curr->stored_length;
            crec.comp_type        = curr->comp_type;
            crec.ref_count        = curr->ref_count;
            memcpy(payload + off, &crec, sizeof(crec));
            off += sizeof(crec);
            curr = curr->next;
        }
    }

    for (int i = 0; i < MAX_FILES; i++) {
        dedup_file_t *f = &g_fs.files[i];
        if (!f->in_use) continue;

        meta_file_rec_t frec;
        memset(&frec, 0, sizeof(frec));
        strncpy(frec.name, f->name, MAX_FILENAME);
        frec.size       = f->size;
        frec.mode       = f->mode;
        frec.uid        = f->uid;
        frec.gid        = f->gid;
        frec.mtime_sec  = f->mtime.tv_sec;
        frec.mtime_nsec = f->mtime.tv_nsec;
        frec.seg_count  = (uint32_t)f->seg_count;
        memcpy(payload + off, &frec, sizeof(frec));
        off += sizeof(frec);

        for (size_t s = 0; s < f->seg_count; s++) {
            meta_seg_rec_t srec;
            srec.chunk_id       = f->segments[s].chunk->chunk_id;
            srec.logical_offset = f->segments[s].logical_offset;
            srec.length         = f->segments[s].length;
            memcpy(payload + off, &srec, sizeof(srec));
            off += sizeof(srec);
        }
    }

    hdr.crc32 = (uint32_t)crc32(0L, payload, (uInt)total_payload);
    int rc1 = write_atomic_mirror(meta_path, &hdr, payload);
    int rc2 = write_atomic_mirror(bak_path, &hdr, payload);

    free(payload);
    pthread_mutex_unlock(&g_fs.store_lock);
    pthread_mutex_unlock(&g_fs.table_lock);

    if (rc1 != 0 || rc2 != 0) {
        fprintf(stderr, "meta_save: failed writing dual-mirror metadata\n");
        return -1;
    }

    printf("Dual-mirror metadata saved (%lu unique chunks, %u files, %zu bytes, CRC32=0x%08x)\n",
           hdr.unique_chunks, hdr.active_files, sizeof(hdr) + total_payload, hdr.crc32);
    return 0;
}

static int load_single_mirror(const char *path, meta_header_t *out_hdr, uint8_t **out_payload) {
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        if (errno == ENOENT) return 1;
        perror("meta_load fopen");
        return -1;
    }

    meta_header_t hdr;
    if (fread(&hdr, sizeof(hdr), 1, fp) != 1) {
        fprintf(stderr, "meta_load [%s]: truncated header\n", path);
        fclose(fp);
        return -1;
    }

    if (memcmp(hdr.magic, META_MAGIC, 8) != 0 || hdr.version != META_VERSION) {
        fprintf(stderr, "meta_load [%s]: invalid metadata magic or version\n", path);
        fclose(fp);
        return -1;
    }

    uint8_t *payload = (hdr.payload_size > 0) ? malloc(hdr.payload_size) : NULL;
    if (hdr.payload_size > 0 && !payload) {
        fclose(fp);
        return -1;
    }

    if (hdr.payload_size > 0 && fread(payload, 1, hdr.payload_size, fp) != hdr.payload_size) {
        fprintf(stderr, "meta_load [%s]: truncated metadata payload\n", path);
        free(payload);
        fclose(fp);
        return -1;
    }
    fclose(fp);

    uint32_t calc_crc = (uint32_t)crc32(0L, payload, (uInt)hdr.payload_size);
    if (calc_crc != hdr.crc32) {
        fprintf(stderr, "meta_load [%s]: CRC32 mismatch! Expected 0x%08x, got 0x%08x\n",
                path, hdr.crc32, calc_crc);
        free(payload);
        return -1;
    }

    *out_hdr = hdr;
    *out_payload = payload;
    return 0;
}

int meta_load(const char *meta_path) {
    char bak_path[PATH_MAX + 64];
    snprintf(bak_path, sizeof(bak_path), "%s.bak", meta_path);

    meta_header_t hdr;
    uint8_t *payload = NULL;
    int used_backup = 0;

    int rc = load_single_mirror(meta_path, &hdr, &payload);
    if (rc != 0) {
        if (rc == -1) {
            fprintf(stderr, "Primary metadata corrupted! Attempting automatic failover to %s...\n", bak_path);
        }
        int bak_rc = load_single_mirror(bak_path, &hdr, &payload);
        if (bak_rc == 1 && rc == 1) return 1;
        if (bak_rc != 0) {
            fprintf(stderr, "meta_load: both primary and backup metadata mirrors are unusable!\n");
            return -1;
        }
        used_backup = 1;
        if (write_atomic_mirror(meta_path, &hdr, payload) == 0) {
            printf("Self-healed primary metadata mirror (%s) from backup mirror!\n", meta_path);
        }
    }

    pthread_mutex_lock(&g_fs.table_lock);
    pthread_mutex_lock(&g_fs.store_lock);

    g_fs.container_write_offset = hdr.container_write_offset;
    g_fs.logical_bytes_written  = hdr.logical_bytes_written;
    g_fs.post_dedup_bytes       = hdr.post_dedup_bytes;
    g_fs.physical_bytes_written = hdr.physical_bytes_written;
    g_fs.unique_chunks          = hdr.unique_chunks;
    g_fs.dedup_hits             = hdr.dedup_hits;

    chunk_entry_t **id_map = (hdr.unique_chunks > 0)
        ? calloc((size_t)hdr.unique_chunks, sizeof(chunk_entry_t *))
        : NULL;

    size_t off = 0;
    for (uint64_t c = 0; c < hdr.unique_chunks; c++) {
        meta_chunk_rec_t crec;
        memcpy(&crec, payload + off, sizeof(crec));
        off += sizeof(crec);

        chunk_entry_t *entry = calloc(1, sizeof(chunk_entry_t));
        memcpy(entry->fp.sha256, crec.sha256, HASH_LEN);
        entry->container_offset = crec.container_offset;
        entry->raw_length       = crec.raw_length;
        entry->stored_length    = crec.stored_length;
        entry->comp_type        = crec.comp_type;
        entry->ref_count        = crec.ref_count;
        entry->chunk_id         = (uint32_t)c;
        store_insert_loaded_chunk(entry);
        if (id_map) id_map[c] = entry;
    }

    for (uint32_t i = 0; i < hdr.active_files && i < MAX_FILES; i++) {
        meta_file_rec_t frec;
        memcpy(&frec, payload + off, sizeof(frec));
        off += sizeof(frec);

        dedup_file_t *f = &g_fs.files[i];
        f->in_use = 1;
        strncpy(f->name, frec.name, MAX_FILENAME);
        f->size          = frec.size;
        f->mode          = frec.mode;
        f->uid           = frec.uid;
        f->gid           = frec.gid;
        f->atime.tv_sec  = frec.mtime_sec;
        f->mtime.tv_sec  = frec.mtime_sec;
        f->ctime.tv_sec  = frec.mtime_sec;
        f->mtime.tv_nsec = frec.mtime_nsec;

        f->seg_count = frec.seg_count;
        f->seg_cap   = (frec.seg_count > 0) ? frec.seg_count : 16;
        f->segments  = calloc(f->seg_cap, sizeof(file_segment_t));

        for (uint32_t s = 0; s < frec.seg_count; s++) {
            meta_seg_rec_t srec;
            memcpy(&srec, payload + off, sizeof(srec));
            off += sizeof(srec);

            if (!id_map || srec.chunk_id >= hdr.unique_chunks || !id_map[srec.chunk_id]) {
                fprintf(stderr, "meta_load: invalid chunk_id %u for file %s\n", srec.chunk_id, f->name);
                free(id_map);
                free(payload);
                pthread_mutex_unlock(&g_fs.store_lock);
                pthread_mutex_unlock(&g_fs.table_lock);
                return -1;
            }
            f->segments[s].chunk          = id_map[srec.chunk_id];
            f->segments[s].logical_offset = srec.logical_offset;
            f->segments[s].length         = srec.length;
        }
    }

    free(id_map);
    free(payload);
    pthread_mutex_unlock(&g_fs.store_lock);
    pthread_mutex_unlock(&g_fs.table_lock);

    printf("Recovered persistent state from %s mirror: %lu unique chunks, %u files (CRC32 verified)\n",
           used_backup ? "BACKUP" : "PRIMARY", hdr.unique_chunks, hdr.active_files);
    return 0;
}
