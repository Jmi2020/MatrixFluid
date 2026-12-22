#!/bin/bash
# Host unit tests. Uses clang by full path: `cc` may be shadowed by another tool.
set -euo pipefail
cd "$(dirname "$0")/../.."
out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
run() { # name, sources...
    local name=$1; shift
    /usr/bin/clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
        -Icomponents/fluid_logic/include -Icomponents/alerts -Icomponents/ota_update -Icomponents/wifi_config -Icomponents/wifi_config/include "tests/host/$name.c" "$@" -o "$out/$name"
    printf '%-18s ' "$name"; "$out/$name"
}
run test_fluid_logic components/fluid_logic/fluid_logic.c
run test_alert_logic components/alerts/alert_logic.c
run test_version_cmp components/ota_update/version_cmp.c
run test_host_check components/wifi_config/host_check.c
run test_json_depth components/wifi_config/json_depth.c
run test_boot_plan components/wifi_config/boot_plan.c
