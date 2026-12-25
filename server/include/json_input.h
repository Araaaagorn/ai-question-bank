#ifndef AIQB_JSON_INPUT_H
#define AIQB_JSON_INPUT_H

#include <stddef.h>
#include <string.h>

static inline int contains_null_escape(const char *body, size_t length) {
    for (size_t i = 0; i + 1 < length; i++) {
        if (body[i] != '\\') continue;
        if (i + 5 < length && memcmp(body + i + 1, "u0000", 5) == 0) return 1;
        i++; /* 跳过完整转义；\\\\u0000 是普通文字，不是 NUL。 */
    }
    return 0;
}

#endif
