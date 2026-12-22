/** @file version_cmp.h  Compares release versions (host-testable, no ESP-IDF includes). */
#pragma once

#include <stdbool.h>

/**
 * True if release `candidate` ("v1.2.3") is newer than the running version. A development build
 * made after a tag ("v1.2.3-4-gabc1234-dirty") already contains that tag. A running version with
 * no number (a bare commit) is older than any release. A candidate with no number is never newer.
 */
bool version_is_newer(const char *candidate, const char *running);
