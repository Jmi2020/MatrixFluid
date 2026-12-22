/** @file host_check.h  Guards against DNS rebinding (host-testable, no ESP-IDF includes). */
#pragma once

#include <stdbool.h>

/**
 * True if an HTTP Host header names this device: an IPv4 address, or one of our own names.
 * Another website can point its own domain at our address, and the browser then treats us as part
 * of that site. The Host header still carries the site's domain, so it is refused here.
 */
bool host_is_ours(const char *host);
