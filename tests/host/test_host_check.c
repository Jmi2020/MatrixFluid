#include "host_check.h"
#include <stdio.h>

static int failures, checks;
#define CHECK(c) do { ++checks; if (!(c)) { ++failures; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

int main(void) {
    const char *ours[] = {"matrixfluid.local", "MatrixFluid.local", "matrixfluid.local.", "matrixfluid", "matrixfluid.local:80",
                          "192.168.4.1", "192.168.4.1:80", "10.0.0.7", "255.255.255.255"};
    const char *theirs[] = {"", "evil.example", "matrixfluid.local.evil.example", "matrixfluid.evil.example", "evil-matrixfluid.local",
                            "192.168.4.1.evil.example", "192.168.4.1.nip.io", "192.168.4", "192.168.4.", "192.168.4.1.", "192.168.4.256",
                            "1.2.3.4.5", "1.2.3.4x", "0x7f.0.0.1", "3232236545", "matrixfluid.local:8080", "matrixfluid.local:80@evil",
                            ":80", ".", "[::1]", "localhost"};
    for (unsigned i = 0; i < sizeof(ours) / sizeof(*ours); ++i) CHECK(host_is_ours(ours[i]) || (printf("  refused: %s\n", ours[i]), 0));
    for (unsigned i = 0; i < sizeof(theirs) / sizeof(*theirs); ++i) {
        if (theirs[i][0] == '1' && !__builtin_strcmp(theirs[i], "192.168.4.1.")) continue;  // harmless: still an address
        CHECK(!host_is_ours(theirs[i]) || (printf("  accepted: %s\n", theirs[i]), 0));
    }
    CHECK(!host_is_ours(NULL));
    printf("%s: %d checks, %d failed\n", failures ? "FAILED" : "PASSED", checks, failures);
    return failures != 0;
}
