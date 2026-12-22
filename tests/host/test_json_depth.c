#include "json_depth.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;
#define CHECK(c) do { ++checks; if (!(c)) { ++failures; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

static bool ok(const char *s) { return json_depth_within(s, strlen(s), 4); }
static bool exact(const char *s, size_t n, unsigned d) {  // Exactly n bytes on the heap, so ASan sees any over-read
    char *b = malloc(n); memcpy(b, s, n); const bool r = json_depth_within(b, n, d); free(b); return r;
}

int main(void) {
    // What the portal page sends: flat objects
    CHECK(ok("{}"));
    CHECK(ok("{\"interval_s\":900,\"duration_s\":7,\"brightness\":3,\"periodic\":true}"));
    CHECK(ok("{\"enabled\":false,\"url\":\"\",\"auth\":\"\"}"));
    CHECK(ok("   \n{ \"a\" : [ 1 , 2 ] }  "));

    // Up to the limit, and one past it
    CHECK(ok("{\"a\":{\"b\":{\"c\":{\"d\":1}}}}"));
    CHECK(!ok("{\"a\":{\"b\":{\"c\":{\"d\":{}}}}}"));
    CHECK(ok("[[[[1]]]]"));
    CHECK(!ok("[[[[[1]]]]]"));
    CHECK(!ok("[[[[["));                     // Unterminated: cJSON recurses before it notices
    CHECK(!ok("{\"a\":[{\"b\":[{}]}]}"));    // Mixed brackets count the same

    // Closed levels do not add up
    CHECK(ok("{\"a\":[[1]],\"b\":[[2]],\"c\":{\"d\":[3]}}"));

    // Brackets inside strings are text: a Wi-Fi password or webhook may contain them
    CHECK(ok("{\"password\":\"[[[[[[[[{{{{{{{{\"}"));
    CHECK(ok("{\"url\":\"https://example.invalid/{{{[[[\",\"auth\":\"]]]}}}\"}"));
    CHECK(ok("{\"p\":\"a\\\"[[[[[[[[[[\",\"q\":1}"));                 // Escaped quote stays inside the string
    CHECK(!ok("{\"p\":\"a\\\\\",\"q\":[[[[[1]]]]]}"));                // Escaped backslash ends it
    CHECK(ok("{\"p\":\"\\\\\\\"[[[[[[\"}"));                           // \\ then \" : still inside
    CHECK(ok("{\"[[[[[[\":1}"));                                      // Keys are strings too
    CHECK(ok("{\"a\":\"[[[[[[[["));                                   // Unterminated string: cJSON refuses it
    CHECK(!ok("[[[[\"]]]]\",[1]]]]]"));                              // Closers inside a string do not lower the count
    CHECK(exact("{\"a\":\"\\", 7, 4));                               // Backslash as the very last byte: no over-read

    // Stray closers must not buy extra depth
    CHECK(!ok("}}}}}{\"a\":[[[[1]]]]}"));
    CHECK(!ok("]]]]][[[[[1"));
    CHECK(!ok("][[[[["));                                             // One stray closer must not cancel an opener
    CHECK(!ok("\xEF\xBB\xBF[[[[[1]]]]]"));                            // A byte-order mark in front changes nothing

    // Bytes after a NUL are still checked, in case the body is ever parsed with its length
    CHECK(!json_depth_within("{}\0[[[[[", 8, 4));
    CHECK(!json_depth_within("[\0[", 3, 1));

    // The attack that overflowed the server stack, and the limit is enforced at any depth setting
    char deep[1025];
    memset(deep, '[', sizeof(deep) - 1);
    deep[sizeof(deep) - 1] = '\0';
    CHECK(!ok(deep));
    CHECK(!json_depth_within("[1]", 3, 0));
    CHECK(json_depth_within("1", 1, 0));
    CHECK(json_depth_within(deep, 3, 3));                            // Only `len` bytes are read
    CHECK(!json_depth_within(deep, 4, 3));
    CHECK(!json_depth_within(NULL, 0, 4));

    printf("%s: %d checks, %d failed\n", failures ? "FAILED" : "PASSED", checks, failures);
    return failures != 0;
}
