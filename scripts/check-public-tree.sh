#!/usr/bin/env bash
# Reject private data, local paths and oversized/game files from the public
# tree. Works with or without a git repository.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

violations=0
fail() {
    echo "public-tree: $*" >&2
    violations=$((violations + 1))
}

files=()
if git -C "$ROOT" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    while IFS= read -r f; do files+=("$f"); done < <(
        { git -C "$ROOT" ls-files; git -C "$ROOT" ls-files --others --exclude-standard; } | sort -u
    )
else
    while IFS= read -r f; do
        files+=("${f#"$ROOT/"}")
    done < <(find "$ROOT" -type f \
        -not -path "$ROOT/.git/*" \
        -not -path "$ROOT/.venv/*" \
        -not -path "$ROOT/build/*" \
        -not -path "$ROOT/data/*" \
        -not -path "$ROOT/external/*" \
        -not -path "$ROOT/private/*" \
        -not -path "$ROOT/app/build/*" \
        -not -path "$ROOT/games/*/local.ini" \
        -not -path "$ROOT/games/*/copied.json" \
        -not -path "$ROOT/.env")
fi

# --- path rules ------------------------------------------------------------
for f in "${files[@]}"; do
    case "$f" in
        .env|private/*|data/*|external/*)
            fail "private file is tracked: $f" ;;
        *.nsp|*.nup|*.nca|*.xci|*.kip|*.romfs|*.exefs|*.tik|*.sav|*.save|*.cnmt|*.nro)
            fail "game/package file is tracked: $f" ;;
        prod.keys|title.keys|dev.keys|keys.dat|keys.txt|keys.ini|*.keys)
            fail "key file is tracked: $f" ;;
        games/*/local.ini|games/*/copied.json)
            fail "a profile's local paths are tracked: $f" ;;
        games/*.jpg|games/*.jpeg|games/*.png|games/*.bmp|games/*.webp)
            fail "game art is tracked: $f" ;;
    esac
    size=0
    if [ -f "$ROOT/$f" ]; then
        size=$(($(wc -c < "$ROOT/$f")))
    fi
    if [ "$size" -gt 4194304 ]; then
        fail "file larger than 4 MiB: $f ($size bytes)"
    fi
done

# --- content rules ---------------------------------------------------------
# Generic local-path patterns. They are split with '' so this script does not
# match itself. Project-specific patterns (reference checkouts, build IDs)
# live in private/denylist.txt, which is never committed. A game's title ID
# (each profile's title_id, and a denylist line that starts with "title:")
# may appear only in game profiles under games/ (and unmodified upstream
# files under third_party/). Game names are allowed everywhere.
patterns=(
    '/ho''me/'
    '/run/me''dia/'
    '/Us''ers/'
)
title_patterns=()
# private/ is git-ignored, so it exists only in the main checkout; a git
# worktree shares the main checkout's .git, which leads to it.
MAIN="$ROOT"
common="$(git -C "$ROOT" rev-parse --path-format=absolute --git-common-dir 2>/dev/null || true)"
[ -n "$common" ] && MAIN="$(dirname "$common")"
DENY="$MAIN/private/denylist.txt"
if [ -f "$DENY" ]; then
    while IFS= read -r line; do
        [ -z "$line" ] && continue
        case "$line" in
            \#*) continue ;;
            title:*) title_patterns+=("${line#title:}") ;;
            *) patterns+=("$line") ;;
        esac
    done < "$DENY"
fi

for prof in "$ROOT"/games/*/profile.ini; do
    [ -f "$prof" ] || continue
    while IFS= read -r id; do
        # Either case: a hex letter matches as [aA]. (BSD sed has no \U.)
        title_patterns+=("$(printf '%s' "$id" | tr 'A-F' 'a-f' |
            sed -e 's/a/[aA]/g;s/b/[bB]/g;s/c/[cC]/g;s/d/[dD]/g;s/e/[eE]/g;s/f/[fF]/g')")
    done < <(sed -nE 's/^[[:space:]]*title_id[[:space:]]*=[[:space:]]*(0[xX])?([0-9A-Fa-f]{16}).*/\2/p' "$prof")
done

# One grep over all files per class of patterns; then name the pattern in
# each file that matched.
TMP=$(mktemp -d)
trap 'rm -rf -- "${TMP:?}"' EXIT
scan=() # text checked for every pattern
named=() # text checked for game names and IDs as well
for f in "${files[@]}"; do
    case "$f" in
        private/*|.env) continue ;;
    esac
    [ -f "$ROOT/$f" ] || continue
    scan+=("$f")
    case "$f" in
        games/*|third_party/*) ;; # profiles; unmodified upstream files
        *) named+=("$f") ;;
    esac
done
check_patterns() { # <message> <pattern file> <files...>
    local what=$1 pf=$2 f p
    shift 2
    [ -s "$pf" ] && [ $# -gt 0 ] || return 0
    local rc=0
    grep -qE -f "$pf" /dev/null || rc=$?
    if [ "$rc" -eq 2 ]; then
        fail "a ${pf##*/} pattern in private/denylist.txt does not compile as a regex; nothing was checked against that list"
        return 0
    fi
    while IFS= read -r -d '' f; do
        while IFS= read -r p; do
            if grep -IqE -- "$p" "$ROOT/$f"; then
                fail "$what '$p' in $f"
            fi
        done < "$pf"
    done < <(cd "$ROOT" && printf '%s\0' "$@" | xargs -0 grep -IlE --null -f "$pf" -- || true)
}
printf '%s\n' "${patterns[@]}" > "$TMP/path"
: > "$TMP/title"
for p in ${title_patterns[@]+"${title_patterns[@]}"}; do
    printf '%s\n' "$p" >> "$TMP/title"
done
check_patterns "private pattern" "$TMP/path" ${scan[@]+"${scan[@]}"}
check_patterns "title ID outside games/:" "$TMP/title" ${named[@]+"${named[@]}"}

if [ "$violations" -ne 0 ]; then
    echo "public-tree: $violations violation(s); refusing to publish." >&2
    exit 1
fi
echo "public-tree: clean"
