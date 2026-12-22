/** @file json_depth.h  Nesting limit for request bodies (host-testable, no ESP-IDF includes). */
#pragma once

#include <stdbool.h>
#include <stddef.h>

/**
 * True if no array or object in the first `len` bytes is nested deeper than `max_depth`.
 * cJSON parses nesting by recursion, about 64 bytes of stack per level, and allows 1000 levels:
 * a body of a few hundred brackets would overflow the web server's stack. Brackets inside
 * strings are text and are not counted, using the same rule as cJSON for where a string ends.
 * The text does not have to be valid JSON; cJSON still checks that afterwards. All `len` bytes are
 * checked on purpose, even past a NUL or the end of the value, so the limit still holds if the body
 * is ever parsed with its length.
 */
bool json_depth_within(const char *text, size_t len, unsigned max_depth);
