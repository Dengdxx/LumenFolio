#pragma once

#include <stdio.h>
#include <sys/stat.h>

#ifdef __cplusplus
extern "C" {
#endif

FILE *host_utf8_fopen(const char *path, const char *mode);
int host_utf8_stat(const char *path, struct stat *info);
int host_utf8_rename(const char *old_path, const char *new_path);
int host_utf8_unlink(const char *path);
int host_utf8_rmdir(const char *path);
int host_utf8_mkdir(const char *path);

#ifdef __cplusplus
}
#endif
