#include "dedupfs.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

int main(int argc, char *argv[]) {
    comp_algo_t comp_mode = COMP_ZLIB6;
    int run_gc = 0;

    char **fuse_argv = calloc((size_t)argc + 1, sizeof(char *));
    if (!fuse_argv) return 1;

    int fuse_argc = 0;
    fuse_argv[fuse_argc++] = argv[0];

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--gc") == 0) {
            run_gc = 1;
        } else if (strncmp(argv[i], "--comp=", 7) == 0) {
            const char *val = argv[i] + 7;
            if (strcmp(val, "lz4") == 0) {
                comp_mode = COMP_LZ4;
            } else if (strcmp(val, "zlib1") == 0) {
                comp_mode = COMP_ZLIB1;
            } else if (strcmp(val, "zlib6") == 0) {
                comp_mode = COMP_ZLIB6;
            } else if (strcmp(val, "none") == 0) {
                comp_mode = COMP_NONE;
            } else {
                fprintf(stderr, "Invalid --comp option '%s'. Use: lz4 | zlib1 | zlib6 | none\n", val);
                free(fuse_argv);
                return 1;
            }
        } else {
            fuse_argv[fuse_argc++] = argv[i];
        }
    }

    if (fs_init("backing/container_0001.bin", comp_mode) != 0) {
        free(fuse_argv);
        return 1;
    }

    if (run_gc) {
        int gc_ret = store_garbage_collect("backing/container_0001.bin", g_fs.meta_path);
        fs_destroy();
        free(fuse_argv);
        return (gc_ret == 0) ? 0 : 1;
    }

    printf("Starting dedupfs with local compression: %s\n", comp_algo_name(comp_mode));

    int ret = fuse_main(fuse_argc, fuse_argv, get_fuse_ops(), NULL);
    fs_destroy();
    free(fuse_argv);
    return ret;
}
