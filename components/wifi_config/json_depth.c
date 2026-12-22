#include "json_depth.h"

bool json_depth_within(const char *text, size_t len, unsigned max_depth) {
    if (!text) {
        return false;
    }
    unsigned depth = 0;
    bool in_string = false;
    for (size_t i = 0; i < len; ++i) {
        const char c = text[i];
        if (in_string) {
            if (c == '\\') {
                ++i;  // The escaped character, even a quote, is part of the string
            } else if (c == '"') {
                in_string = false;
            }
        } else if (c == '"') {
            in_string = true;
        } else if (c == '[' || c == '{') {
            if (++depth > max_depth) {
                return false;
            }
        } else if ((c == ']' || c == '}') && depth > 0) {
            --depth;  // Never below zero, so stray closers cannot pay for deeper nesting later
        }
    }
    return true;
}
