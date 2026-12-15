#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DT_UNKNOWN 0
#define DT_DIR 4
#define DT_REG 8

typedef struct host_dir DIR;

struct dirent {
    char d_name[1024];
    unsigned char d_type;
};

DIR *opendir(const char *path);
struct dirent *readdir(DIR *directory);
int closedir(DIR *directory);

#ifdef __cplusplus
}
#endif
