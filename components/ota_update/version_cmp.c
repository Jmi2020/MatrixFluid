#include "version_cmp.h"

static bool parse(const char *s, unsigned long out[3]) {
    if (*s == 'v' || *s == 'V') {
        ++s;
    }
    for (int i = 0; i < 3; ++i) {
        if (*s < '0' || *s > '9') {
            return false;
        }
        unsigned long n = 0;
        int digits = 0;
        for (; *s >= '0' && *s <= '9'; ++s) {
            if (++digits > 6) {
                return false;
            }
            n = n * 10 + (unsigned long)(*s - '0');
        }
        out[i] = n;
        if (i < 2) {
            if (*s != '.') {
                return false;
            }
            ++s;
        }
    }
    return *s == '\0' || *s == '-';
}

bool version_is_newer(const char *candidate, const char *running) {
    unsigned long c[3], r[3];
    if (!parse(candidate, c)) {
        return false;
    }
    if (!parse(running, r)) {
        return true;
    }
    for (int i = 0; i < 3; ++i) {
        if (c[i] != r[i]) {
            return c[i] > r[i];
        }
    }
    return false;
}
