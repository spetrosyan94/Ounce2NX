#!/usr/bin/env bash
# Export committed sources only. Never patch a working checkout or reuse objects.
set -euo pipefail
cd "$(dirname "$0")/../.."
out=$(mktemp -d "${TMPDIR:-/tmp}/ounce2nx-star-fox.XXXXXXXX")
trap 'rm -rf -- "$out"' EXIT
git archive HEAD -- . ':!games/*' | tar -xf - -C "$out"
git archive HEAD -- games/local.ini.template | tar -xf - -C "$out"
patch=$out/ports/star-fox/runtime.patch
(
    cd "$out"
    git apply --no-index --whitespace=error "$patch"
    git apply --no-index --whitespace=error ports/star-fox/display.patch
)
trap - EXIT
printf '%s\n' "$out"
