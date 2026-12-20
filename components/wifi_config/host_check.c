#include "host_check.h"

#include <stddef.h>
#include <string.h>
#include <strings.h>

static bool is_ipv4(const char *s, size_t len) {
    int parts = 0;
    size_t i = 0;
    while (parts < 4) {
        int value = 0, digits = 0;
        for (; i < len && s[i] >= '0' && s[i] <= '9'; ++i) {
            value = value * 10 + (s[i] - '0');
            if (++digits > 3) {
                return false;
            }
        }
        if (digits == 0 || value > 255) {
            return false;
        }
        if (++parts == 4) {
            return i == len;
        }
        if (i >= len || s[i++] != '.') {
            return false;
        }
    }
    return false;
}

bool host_is_ours(const char *host) {
    static const char *const NAMES[] = {"matrixfluid.local", "matrixfluid"};
    if (!host) {
        return false;
    }
    size_t len = strcspn(host, ":");
    if (host[len] == ':' && strcmp(host + len, ":80") != 0) {
        return false;
    }
    if (len > 0 && host[len - 1] == '.') {
        --len;  // "matrixfluid.local." is the same name
    }
    for (size_t i = 0; i < sizeof(NAMES) / sizeof(NAMES[0]); ++i) {
        if (len == strlen(NAMES[i]) && strncasecmp(host, NAMES[i], len) == 0) {
            return true;
        }
    }
    return is_ipv4(host, len);
}
