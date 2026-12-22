#include "version_cmp.h"
#include <stdio.h>

static int failures, checks;
#define CHECK(c) do { ++checks; if (!(c)) { ++failures; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

int main(void) {
    CHECK(version_is_newer("v1.0.1", "v1.0.0"));
    CHECK(version_is_newer("v1.10.0", "v1.9.9"));   // numeric, not alphabetical
    CHECK(version_is_newer("v2.0.0", "v1.99.99"));
    CHECK(!version_is_newer("v1.0.0", "v1.0.0"));
    CHECK(!version_is_newer("v1.0.0", "v1.0.1"));   // never offer a downgrade
    CHECK(!version_is_newer("v1.9.9", "v1.10.0"));
    CHECK(!version_is_newer("v1.0.0", "v1.0.0-4-gabc1234-dirty"));
    CHECK(version_is_newer("v1.0.1", "v1.0.0-4-gabc1234-dirty"));
    CHECK(version_is_newer("v1.0.0", "52531f5-dirty"));
    CHECK(version_is_newer("v1.0.0", "1234567"));   // all-digit commit hash
    CHECK(version_is_newer("v1.0.0", ""));
    CHECK(!version_is_newer("", "v1.0.0"));
    CHECK(!version_is_newer("52531f5", "52531f4"));
    CHECK(!version_is_newer("v1.0", "v0.9.0"));
    CHECK(!version_is_newer("v1.0.0junk", "v0.9.0"));
    CHECK(!version_is_newer("v9999999.0.0", "v1.0.0"));
    printf("%s: %d checks, %d failed\n", failures ? "FAILED" : "PASSED", checks, failures);
    return failures != 0;
}
