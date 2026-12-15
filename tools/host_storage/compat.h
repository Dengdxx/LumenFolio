#pragma once

#include <stddef.h>
#include <string.h>

static inline size_t lumen_host_strlcpy(char *destination, const char *source, size_t size)
{
    const size_t length = strlen(source);
    if (size != 0) {
        const size_t copied = length >= size ? size - 1 : length;
        memcpy(destination, source, copied);
        destination[copied] = '\0';
    }
    return length;
}

static inline size_t lumen_host_strlcat(char *destination, const char *source, size_t size)
{
    const size_t destination_length = strnlen(destination, size);
    if (destination_length == size) return size + strlen(source);
    const size_t source_length = strlen(source);
    const size_t available = size - destination_length - 1;
    const size_t copied = source_length < available ? source_length : available;
    if (copied != 0) memcpy(destination + destination_length, source, copied);
    destination[destination_length + copied] = '\0';
    return destination_length + source_length;
}

#define strlcpy lumen_host_strlcpy
#define strlcat lumen_host_strlcat
