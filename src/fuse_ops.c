#include "dedupfs.h"
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdio.h>

dedupfs_state_t g_fs;

int fs_init(const char *container_path, comp_algo_t comp_mode) {
    g_fs.comp_mode = comp_mode;
    memset(&g_fs, 0, sizeof(g_fs));
    g_fs.comp_mode = comp_mode;
    g_fs.comp_mode = comp_mode;
    chunker_init();

    pthread_mutex_init(&g_fs.table_lock, NULL);
    pthread_mutex_init(&g_fs.store_lock, NULL);

    for (int i = 0; i < MAX_FILES; i++) {
        pthread_rwlock_init(&g_fs.files[i].lock, NULL);
    }

    g_fs.container_fd = open(container_path, O_CREAT | O_RDWR, 0644);
    if (g_fs.container_fd < 0) {
        perror("Failed to open backing container");
        return -1;
    }
    char resolved_dir[PATH_MAX];
    if (realpath("backing", resolved_dir) != NULL) {
        snprintf(g_fs.meta_path, sizeof(g_fs.meta_path), "%s/dedupfs.meta", resolved_dir);
    } else {
        strncpy(g_fs.meta_path, "backing/dedupfs.meta", sizeof(g_fs.meta_path) - 1);
    }
    if (meta_load(g_fs.meta_path) < 0) {
        fprintf(stderr, "Failed to load persistent metadata\n");
        return -1;
    }
    return 0;
}

void fs_destroy(void) {
    meta_save(g_fs.meta_path);
    struct stat mst;
    uint64_t meta_sz = (stat(g_fs.meta_path, &mst) == 0) ? (uint64_t)mst.st_size : 0;
    store_print_stats(meta_sz);

    pthread_mutex_lock(&g_fs.table_lock);
    for (int i = 0; i < MAX_FILES; i++) {
        pthread_rwlock_wrlock(&g_fs.files[i].lock);
        if (g_fs.files[i].in_use) {
            for (size_t s = 0; s < g_fs.files[i].seg_count; s++) {
                store_release_chunk(g_fs.files[i].segments[s].chunk);
            }
            free(g_fs.files[i].segments);
            g_fs.files[i].segments = NULL;
            g_fs.files[i].in_use = 0;
        }
        pthread_rwlock_unlock(&g_fs.files[i].lock);
        pthread_rwlock_destroy(&g_fs.files[i].lock);
    }
    pthread_mutex_unlock(&g_fs.table_lock);

    pthread_mutex_lock(&g_fs.store_lock);
    for (int b = 0; b < FP_BUCKETS; b++) {
        chunk_entry_t *curr = g_fs.fp_table[b];
        while (curr) {
            chunk_entry_t *next = curr->next;
            free(curr);
            curr = next;
        }
        g_fs.fp_table[b] = NULL;
    }
    if (g_fs.container_fd >= 0) {
        close(g_fs.container_fd);
    }
    pthread_mutex_unlock(&g_fs.store_lock);

    pthread_mutex_destroy(&g_fs.table_lock);
    pthread_mutex_destroy(&g_fs.store_lock);
}

static dedup_file_t *find_file_locked(const char *path) {
    if (path[0] == '/') path++;
    if (path[0] == '\0') return NULL;

    for (int i = 0; i < MAX_FILES; i++) {
        if (g_fs.files[i].in_use && strcmp(g_fs.files[i].name, path) == 0) {
            return &g_fs.files[i];
        }
    }
    return NULL;
}

static int file_append_segment(dedup_file_t *f, chunk_entry_t *chunk, uint64_t logical_offset, uint32_t length) {
    if (f->seg_count == f->seg_cap) {
        size_t new_cap = (f->seg_cap == 0) ? 16 : f->seg_cap * 2;
        file_segment_t *new_segs = realloc(f->segments, new_cap * sizeof(file_segment_t));
        if (!new_segs) return -ENOMEM;
        f->segments = new_segs;
        f->seg_cap = new_cap;
    }
    f->segments[f->seg_count].chunk = chunk;
    f->segments[f->seg_count].logical_offset = logical_offset;
    f->segments[f->seg_count].length = length;
    f->seg_count++;
    return 0;
}

static void file_clear_segments(dedup_file_t *f) {
    for (size_t i = 0; i < f->seg_count; i++) {
        store_release_chunk(f->segments[i].chunk);
    }
    free(f->segments);
    f->segments = NULL;
    f->seg_count = 0;
    f->seg_cap = 0;
    f->size = 0;
}

static int dedup_getattr(const char *path, struct stat *stbuf, struct fuse_file_info *fi) {
    (void)fi;
    memset(stbuf, 0, sizeof(struct stat));

    if (strcmp(path, "/") == 0) {
        stbuf->st_mode = S_IFDIR | 0755;
        stbuf->st_nlink = 2;
        stbuf->st_uid = getuid();
        stbuf->st_gid = getgid();
        return 0;
    }

    pthread_mutex_lock(&g_fs.table_lock);
    dedup_file_t *f = find_file_locked(path);
    if (!f) {
        pthread_mutex_unlock(&g_fs.table_lock);
        return -ENOENT;
    }

    pthread_rwlock_rdlock(&f->lock);
    pthread_mutex_unlock(&g_fs.table_lock);

    stbuf->st_mode = S_IFREG | f->mode;
    stbuf->st_nlink = 1;
    stbuf->st_size = (off_t)f->size;
    stbuf->st_uid = f->uid;
    stbuf->st_gid = f->gid;
    stbuf->st_atim = f->atime;
    stbuf->st_mtim = f->mtime;
    stbuf->st_ctim = f->ctime;

    pthread_rwlock_unlock(&f->lock);
    return 0;
}

static int dedup_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                         off_t offset, struct fuse_file_info *fi, enum fuse_readdir_flags flags) {
    (void)offset;
    (void)fi;
    (void)flags;

    if (strcmp(path, "/") != 0) return -ENOENT;

    filler(buf, ".", NULL, 0, 0);
    filler(buf, "..", NULL, 0, 0);

    pthread_mutex_lock(&g_fs.table_lock);
    for (int i = 0; i < MAX_FILES; i++) {
        if (g_fs.files[i].in_use) {
            filler(buf, g_fs.files[i].name, NULL, 0, 0);
        }
    }
    pthread_mutex_unlock(&g_fs.table_lock);
    return 0;
}

static int dedup_create(const char *path, mode_t mode, struct fuse_file_info *fi) {
    (void)fi;
    const char *name = (path[0] == '/') ? path + 1 : path;
    if (strlen(name) == 0 || strlen(name) > MAX_FILENAME) return -ENAMETOOLONG;

    pthread_mutex_lock(&g_fs.table_lock);
    if (find_file_locked(path) != NULL) {
        pthread_mutex_unlock(&g_fs.table_lock);
        return -EEXIST;
    }

    dedup_file_t *slot = NULL;
    for (int i = 0; i < MAX_FILES; i++) {
        if (!g_fs.files[i].in_use) {
            slot = &g_fs.files[i];
            break;
        }
    }
    if (!slot) {
        pthread_mutex_unlock(&g_fs.table_lock);
        return -ENOSPC;
    }

    pthread_rwlock_wrlock(&slot->lock);
    slot->in_use = 1;
    strncpy(slot->name, name, MAX_FILENAME);
    slot->name[MAX_FILENAME] = '\0';
    slot->segments = NULL;
    slot->seg_count = 0;
    slot->seg_cap = 0;
    slot->size = 0;
    slot->mode = mode & 0777;
    slot->uid = getuid();
    slot->gid = getgid();

    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    slot->atime = slot->mtime = slot->ctime = now;

    pthread_rwlock_unlock(&slot->lock);
    pthread_mutex_unlock(&g_fs.table_lock);
    return 0;
}

static int dedup_open(const char *path, struct fuse_file_info *fi) {
    (void)fi;
    pthread_mutex_lock(&g_fs.table_lock);
    dedup_file_t *f = find_file_locked(path);
    pthread_mutex_unlock(&g_fs.table_lock);
    return f ? 0 : -ENOENT;
}

static int dedup_read(const char *path, char *buf, size_t size, off_t offset, struct fuse_file_info *fi) {
    struct timespec t_start;
    clock_gettime(CLOCK_MONOTONIC, &t_start);
    (void)fi;
    pthread_mutex_lock(&g_fs.table_lock);
    dedup_file_t *f = find_file_locked(path);
    if (!f) {
        pthread_mutex_unlock(&g_fs.table_lock);
        return -ENOENT;
    }

    pthread_rwlock_rdlock(&f->lock);
    pthread_mutex_unlock(&g_fs.table_lock);

    if ((size_t)offset >= f->size) {
        pthread_rwlock_unlock(&f->lock);
        return 0;
    }
    if ((size_t)offset + size > f->size) {
        size = f->size - (size_t)offset;
    }

    size_t total_read = 0;
    uint64_t req_start = (uint64_t)offset;
    uint64_t req_end = req_start + size;

    for (size_t i = 0; i < f->seg_count && total_read < size; i++) {
        file_segment_t *seg = &f->segments[i];
        uint64_t seg_start = seg->logical_offset;
        uint64_t seg_end = seg_start + seg->length;

        if (seg_end <= req_start) continue;
        if (seg_start >= req_end) break;

        uint64_t copy_start = (req_start > seg_start) ? req_start : seg_start;
        uint64_t copy_end = (req_end < seg_end) ? req_end : seg_end;
        size_t chunk_off = (size_t)(copy_start - seg_start);
        size_t copy_len = (size_t)(copy_end - copy_start);

        ssize_t r = store_read_chunk(seg->chunk, (uint8_t *)buf + total_read, chunk_off, copy_len);
        if (r < 0) {
            pthread_rwlock_unlock(&f->lock);
            return -EIO;
        }
        total_read += (size_t)r;
    }

    clock_gettime(CLOCK_REALTIME, &f->atime);
    pthread_rwlock_unlock(&f->lock);
    struct timespec t_end;
    clock_gettime(CLOCK_MONOTONIC, &t_end);
    uint64_t dt = (uint64_t)(t_end.tv_sec - t_start.tv_sec) * 1000000000ULL + (uint64_t)(t_end.tv_nsec - t_start.tv_nsec);
    __sync_fetch_and_add(&g_fs.restore_bytes, total_read);
    __sync_fetch_and_add(&g_fs.restore_ns, dt);
    return (int)total_read;
}

static int dedup_write(const char *path, const char *buf, size_t size, off_t offset, struct fuse_file_info *fi) {
    struct timespec t_start;
    clock_gettime(CLOCK_MONOTONIC, &t_start);
    (void)fi;
    pthread_mutex_lock(&g_fs.table_lock);
    dedup_file_t *f = find_file_locked(path);
    if (!f) {
        pthread_mutex_unlock(&g_fs.table_lock);
        return -ENOENT;
    }

    pthread_rwlock_wrlock(&f->lock);
    pthread_mutex_unlock(&g_fs.table_lock);

    if (offset == 0 && f->seg_count > 0) {
        file_clear_segments(f);
    }

    if ((size_t)offset != f->size) {
        pthread_rwlock_unlock(&f->lock);
        return -ENOTSUP;
    }

    size_t pos = 0;
    const uint8_t *ubuf = (const uint8_t *)buf;

    while (pos < size) {
        size_t cut = fastcdc_cut(ubuf + pos, size - pos);
        chunk_entry_t *entry = store_put_chunk(ubuf + pos, (uint32_t)cut);
        if (!entry) {
            pthread_rwlock_unlock(&f->lock);
            return -EIO;
        }

        if (file_append_segment(f, entry, f->size, (uint32_t)cut) != 0) {
            store_release_chunk(entry);
            pthread_rwlock_unlock(&f->lock);
            return -ENOMEM;
        }

        f->size += cut;
        pos += cut;
    }

    clock_gettime(CLOCK_REALTIME, &f->mtime);
    pthread_rwlock_unlock(&f->lock);
    struct timespec t_end;
    clock_gettime(CLOCK_MONOTONIC, &t_end);
    uint64_t dt = (uint64_t)(t_end.tv_sec - t_start.tv_sec) * 1000000000ULL + (uint64_t)(t_end.tv_nsec - t_start.tv_nsec);
    __sync_fetch_and_add(&g_fs.ingest_ns, dt);
    return (int)size;
}

static int dedup_truncate(const char *path, off_t size, struct fuse_file_info *fi) {
    (void)fi;
    if (size != 0) return -ENOTSUP;

    pthread_mutex_lock(&g_fs.table_lock);
    dedup_file_t *f = find_file_locked(path);
    if (!f) {
        pthread_mutex_unlock(&g_fs.table_lock);
        return -ENOENT;
    }

    pthread_rwlock_wrlock(&f->lock);
    pthread_mutex_unlock(&g_fs.table_lock);

    file_clear_segments(f);
    clock_gettime(CLOCK_REALTIME, &f->mtime);

    pthread_rwlock_unlock(&f->lock);
    return 0;
}

static int dedup_unlink(const char *path) {
    pthread_mutex_lock(&g_fs.table_lock);
    dedup_file_t *f = find_file_locked(path);
    if (!f) {
        pthread_mutex_unlock(&g_fs.table_lock);
        return -ENOENT;
    }

    pthread_rwlock_wrlock(&f->lock);
    file_clear_segments(f);
    f->in_use = 0;
    pthread_rwlock_unlock(&f->lock);

    pthread_mutex_unlock(&g_fs.table_lock);
    return 0;
}

static const struct fuse_operations dedup_ops = {
    .getattr  = dedup_getattr,
    .readdir  = dedup_readdir,
    .create   = dedup_create,
    .open     = dedup_open,
    .read     = dedup_read,
    .write    = dedup_write,
    .truncate = dedup_truncate,
    .unlink   = dedup_unlink,
   };
const struct fuse_operations *get_fuse_ops(void) {
return &dedup_ops;
}
