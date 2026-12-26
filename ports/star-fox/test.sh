#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
cc -std=c11 -Wall -Werror -Isrc/runtime -x c -o "$tmp/check" - <<'C'
#include <assert.h>
#include <stdio.h>
#include "sf_identity.h"
int main(void)
{
    unsigned seen = 0;
    char name[32], id[33];
    assert(!sf_accept_module("unknown", sf_modules[0].id, &seen));
    assert(!sf_accept_module("main", "wrong", &seen));
    for (unsigned i = 0; i < SF_MODULE_COUNT; ++i) {
        assert(scanf("%31s %32s", name, id) == 2);
        assert(sf_accept_module(name, id, &seen));
        assert(!sf_accept_module(name, id, &seen));
    }
    assert(scanf("%31s", name) == EOF);
}
C
profile=games/star-fox/profile.ini
awk '$1 == "module_id" {print $3, $4}' "$profile" | "$tmp/check"
for change in 's/star-fox/other/' 's/131072/131073/' 's/0x0100839f67bb0000/0x1/'; do
    sed "$change" "$profile" > "$tmp/profile.ini"
    for flag in --runtime-only --packed --update --module-dump; do
        if python3 scripts/pack-game.py pack "$tmp" "$flag" > "$tmp/log" 2>&1; then
            exit 1
        fi
        grep -q 'only supports Star Fox v131072' "$tmp/log" || { cat "$tmp/log"; exit 1; }
    done
done
echo "Star Fox module and packaging checks passed"

cc -std=c11 -Wall -Werror -Iinclude/o2n ports/star-fox/check-budget.c -o "$tmp/check-budget"
"$tmp/check-budget"
echo "Frame generation memory checks passed"
