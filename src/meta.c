#include "dedupfs.h"
#include <zlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

#define META_MAGIC   "DDUPMETA"
#define META_VERSION 1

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
    uint8_t  sha256[HASH_LEN];
    uint64_t logical_offset;
    uint32_t length;
} meta_seg_rec_t;

int meta_save(const char *meta_path) {
    char tmp_path[512];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", meta_path);

    FILE *fp = fopen(tmp_path, "wb");
    if (!fp) {
        perror("meta_save fopen");
        return -1;
    }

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
    for (int i = 0; i < MAX_FILES; i++) {
        if (g_fs.files[i].in_use) active_files++;
    }
    hdr.active_files = active_files;

    // Reserve header space; we will rewrite with final CRC32 and payload_size
    if (fwrite(&hdr, sizeof(hdr), 1, fp) != 1) goto fail;

    uLong crc = crc32(0L, Z_NULL, 0);
    uint64_t payload_bytes = 0;

    // 1. Serialize all unique chunks in the Fingerprint Index
    for (int b = 0; b < FP_BUCKETS; b++) {
        chunk_entry_t *curr = g_fs.fp_table[b];
        while (curr) {
            meta_chunk_rec_t crec;
            memcpy(crec.sha256, curr->fp.sha256, HASH_LEN);
            crec.container_offset = curr->container_offset;
            crec.raw_length       = curr->raw_length;
            crec.stored_length    = curr->stored_length;
            crec.comp_type        = curr->comp_type;
            crec.ref_count        = curr->ref_count;

            if (fwrite(&crec, sizeof(crec), 1, fp) != 1) goto fail;
            crc = crc32(crc, (const Bytef *)&crec, sizeof(crec));
            payload_bytes += sizeof(crec);
            curr = curr->next;
        }
    }

    // 2. Serialize all active files and their segment recipes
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

        if (fwrite(&frec, sizeof(frec), 1, fp) != 1) goto fail;
        crc = crc32(crc, (const Bytef *)&frec, sizeof(frec));
        payload_bytes += sizeof(frec);

        for (size_t s = 0; s < f->seg_count; s++) {
            meta_seg_rec_t srec;
            memcpy(srec.sha256, f->segments[s].chunk->fp.sha256, HASH_LEN);
            srec.logical_offset = f->segments[s].logical_offset;
            srec.length         = f->segments[s].length;

            if (fwrite(&srec, sizeof(srec), 1, fp) != 1) goto fail;
            crc = crc32(crc, (const Bytef *)&srec, sizeof(srec));
            payload_bytes += sizeof(srec);
        }
    }

    hdr.crc32 = (uint32_t)crc;
    hdr.payload_size = payload_bytes;

    rewind(fp);
    if (fwrite(&hdr, sizeof(hdr), 1, fp) != 1) goto fail;

    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);

    pthread_mutex_unlock(&g_fs.store_lock);
    pthread_mutex_unlock(&g_fs.table_lock);

    if (rename(tmp_path, meta_path) != 0) {
        perror("meta_save rename");
        return -1;
    }

    printf("Metadata checkpoint saved (%lu unique chunks, %u files, CRC32=0x%08x)\n",
           hdr.unique_chunks, hdr.active_files, hdr.crc32);
    return 0;

fail:
    fclose(fp);
    unlink(tmp_path);
    pthread_mutex_unlock(&g_fs.store_lock);
    pthread_mutex_unlock(&g_fs.table_lock);
    return -1;
}

int meta_load(const char *meta_path) {
    FILE *fp = fopen(meta_path, "rb");
    if (!fp) {
        if (errno == ENOENT) return 1; // Fresh mount, no existing metadata
        perror("meta_load fopen");
        return -1;
    }

    meta_header_t hdr;
    if (fread(&hdr, sizeof(hdr), 1, fp) != 1) {
        fclose(fp);
        return -1;
    }

    if (memcmp(hdr.magic, META_MAGIC, 8) != 0 || hdr.version != META_VERSION) {
        fprintf(stderr, "meta_load: invalid metadata magic or version\n");
        fclose(fp);
        return -1;
    }

    uint8_t *payload = malloc(hdr.payload_size);
    if (!payload) {
        fclose(fp);
        return -1;
    }

    if (hdr.payload_size > 0 && fread(payload, 1, hdr.payload_size, fp) != hdr.payload_size) {
        fprintf(stderr, "meta_load: truncated metadata payload\n");
        free(payload);
        fclose(fp);
        return -1;
    }
    fclose(fp);

    uint32_t calc_crc = (uint32_t)crc32(0L, payload, (uInt)hdr.payload_size);
    if (calc_crc != hdr.crc32) {
        fprintf(stderr, "meta_load: CRC32 mismatch! Expected 0x%08x, got 0x%08x\n", hdr.crc32, calc_crc);
        free(payload);
        return -1;
    }

    pthread_mutex_lock(&g_fs.table_lock);
    pthread_mutex_lock(&g_fs.store_lock);

    g_fs.container_write_offset = hdr.container_write_offset;
    g_fs.logical_bytes_written  = hdr.logical_bytes_written;
    g_fs.post_dedup_bytes       = hdr.post_dedup_bytes;
    g_fs.physical_bytes_written = hdr.physical_bytes_written;
    g_fs.unique_chunks          = hdr.unique_chunks;
    g_fs.dedup_hits             = hdr.dedup_hits;

    size_t off = 0;

    // 1. Rebuild Fingerprint Index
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
        store_insert_loaded_chunk(entry);
    }

    // 2. Rebuild File Namespace & Segment Recipes
    for (uint32_t i = 0; i < hdr.active_files && i < MAX_FILES; i++) {
        meta_file_rec_t frec;
        memcpy(&frec, payload + off, sizeof(frec));
        off += sizeof(frec);

        dedup_file_t *f = &g_fs.files[i];
        f->in_use = 1;
        strncpy(f->name, frec.name, MAX_FILENAME);
        f->size         = frec.size;
        f->mode         = frec.mode;
        f->uid          = frec.uid;
        f->gid          = frec.gid;
        f->atime.tv_sec = frec.mtime_sec;
        f->mtime.tv_sec = frec.mtime_sec;
        f->ctime.tv_sec = frec.mtime_sec;
        f->mtime.tv_nsec = frec.mtime_nsec;

        f->seg_count = frec.seg_count;
        f->seg_cap   = (frec.seg_count > 0) ? frec.seg_count : 16;
        f->segments  = calloc(f->seg_cap, sizeof(file_segment_t));

        for (uint32_t s = 0; s < frec.seg_count; s++) {
            meta_seg_rec_t srec;
            memcpy(&srec, payload + off, sizeof(srec));
            off += sizeof(srec);

            fingerprint_t fp_key;
            memcpy(fp_key.sha256, srec.sha256, HASH_LEN);
            chunk_entry_t *chunk = store_lookup_chunk(&fp_key);
            if (!chunk) {
                fprintf(stderr, "meta_load: missing chunk reference for file %s\n", f->name);
                free(payload);
                pthread_mutex_unlock(&g_fs.store_lock);
                pthread_mutex_unlock(&g_fs.table_lock);
                return -1;
            }
            f->segments[s].chunk          = chunk;
            f->segments[s].logical_offset = srec.logical_offset;
            f->segments[s].length         = srec.length;
        }
    }

    free(payload);
    pthread_mutex_unlock(&g_fs.store_lock);
    pthread_mutex_unlock(&g_fs.table_lock);

    printf("Recovered persistent state: %lu unique chunks, %u files (CRC32 verified)\n",
           hdr.unique_chunks, hdr.active_files);
    return 0;
}
