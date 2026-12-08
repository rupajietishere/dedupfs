#ifndef DEDUPFS_H
#define DEDUPFS_H

#define FUSE_USE_VERSION 31

#include <fuse3/fuse.h>
#include <stdint.h>
#include <stddef.h>
#include <time.h>
#include <pthread.h>
#include <limits.h>

#define MAX_FILES       128
#define MAX_FILENAME    255
#define HASH_LEN        32
#define FP_BUCKETS      65536

#define CHUNK_MIN_SIZE  4096
#define CHUNK_AVG_SIZE  8192
#define CHUNK_MAX_SIZE  12288

typedef enum {
    COMP_NONE   = 0,
    COMP_LZ4    = 1,
    COMP_ZLIB1  = 2,
    COMP_ZLIB6  = 3
} comp_algo_t;

typedef struct {
    uint8_t sha256[HASH_LEN];
} fingerprint_t;

typedef struct chunk_entry {
    fingerprint_t fp;
    uint64_t container_offset;
    uint32_t raw_length;
    uint32_t stored_length;
    uint8_t  comp_type;
    uint32_t ref_count;
    uint32_t chunk_id;
    struct chunk_entry *next;
} chunk_entry_t;

typedef struct {
    chunk_entry_t *chunk;
    uint64_t logical_offset;
    uint32_t length;
} file_segment_t;

typedef struct {
    int in_use;
    char name[MAX_FILENAME + 1];
    file_segment_t *segments;
    size_t seg_count;
    size_t seg_cap;
    size_t size;
    mode_t mode;
    uid_t uid;
    gid_t gid;
    struct timespec atime;
    struct timespec mtime;
    struct timespec ctime;
    pthread_rwlock_t lock;
} dedup_file_t;

typedef struct {
    dedup_file_t files[MAX_FILES];
    pthread_mutex_t table_lock;

    chunk_entry_t *fp_table[FP_BUCKETS];
    int container_fd;
    char meta_path[PATH_MAX + 32];
    comp_algo_t comp_mode;
    uint64_t container_write_offset;
    uint64_t logical_bytes_written;
    uint64_t post_dedup_bytes;
    uint64_t physical_bytes_written;
    uint64_t unique_chunks;
    uint64_t dedup_hits;
    uint64_t ingest_ns;
    uint64_t restore_bytes;
    uint64_t restore_ns;
    pthread_mutex_t store_lock;
} dedupfs_state_t;

extern dedupfs_state_t g_fs;

int  fs_init(const char *container_path, comp_algo_t comp_mode);
void fs_destroy(void);
const struct fuse_operations *get_fuse_ops(void);
const char *comp_algo_name(comp_algo_t algo);

void   chunker_init(void);
size_t fastcdc_cut(const uint8_t *src, size_t len);
void   compute_sha256(const uint8_t *data, size_t len, fingerprint_t *out_fp);

chunk_entry_t *store_put_chunk(const uint8_t *data, uint32_t len);
chunk_entry_t *store_lookup_chunk(const fingerprint_t *fp);
void           store_insert_loaded_chunk(chunk_entry_t *entry);
ssize_t        store_read_chunk(const chunk_entry_t *entry, uint8_t *dst, size_t offset, size_t len);
void           store_release_chunk(chunk_entry_t *entry);
void           store_print_stats(uint64_t meta_bytes);
int            store_garbage_collect(const char *container_path, const char *meta_path);

int meta_save(const char *meta_path);
int meta_load(const char *meta_path);

#endif
