#!/usr/bin/env bash
# Offline guard tests. Run with bash driscord/test_checkout.sh.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
tmpdir="$(cd "${TMPDIR:-/tmp}" && pwd -P)"
tmp="$(mktemp -d "$tmpdir/webrtc-checkout.XXXXXXXX")"
trap 'rm -rf -- "$tmp"' EXIT
mkdir "$tmp/driscord"
cp "$here"/{build_sdk.sh,depot_tools_revision.txt} "$tmp/driscord/"
build="$tmp/driscord/build_sdk.sh"

# Empty PATH and environment: no network clients, credentials or real Git.
cat > "$tmp/stubs" <<'SH'
dirname() { /usr/bin/dirname "$@"; }
tr() { /usr/bin/tr "$@"; }
mkdir() { /usr/bin/mkdir "$@"; }
find() { /usr/bin/find "$@"; }
flock() { :; }
if [[ "${DRISCORD_WEBRTC_SKIP_SYNC:-0}" == 1 ]]; then
    ccache() { return 1; }
fi
git() {
    [[ "$*" == *"rev-parse --show-toplevel" && -n "${FAKE_ROOT:-}" ]] || return 128
    echo "$FAKE_ROOT"
}
SH

reject() {
    local tree="$1" expected="$2" before log
    shift 2
    before="$(mktemp -d "$tmp/before.XXXXXXXX")"
    cp -R "$tree/." "$before"
    if log="$(env -i PATH="$tmp/empty" BASH_ENV="$tmp/stubs" DRISCORD_WEBRTC_REVISION="$(printf '%040d' 1)" "$@" 2>&1)" ||
        [[ "$log" != *"$expected"* || "$log" != *"$tree"* ]]; then
        printf 'Expected rejection: %s\nGot: %s\n' "$expected" "$log" >&2
        exit 1
    fi
    diff -r "$before" "$tree"
}

tree="$tmp/offline"
mkdir -p "$tree/.driscord-opus-staging"
echo keep > "$tree/.driscord-opus-staging/keep"
offline=(DRISCORD_WEBRTC_SKIP_SYNC=1 DRISCORD_WEBRTC_CHECKOUT_ROOT="$tree" "$BASH" "$build")
reject "$tree" "missing checkout directory $tree/src" "${offline[@]}"
mkdir "$tree/src"
reject "$tree" "missing Git metadata" "${offline[@]}"
mkdir "$tree/src/.git"
reject "$tree" "cannot resolve Git root" "${offline[@]}"
reject "$tree" "unexpected Git root" FAKE_ROOT="$tree" "${offline[@]}"
reject "$tree" "missing checkout directory $tree/src/build" FAKE_ROOT="$tree/src" "${offline[@]}"

for target in desktop android; do
    tree="$tmp/volume/fork/tree"
    if [[ "$target" == android ]]; then tree="$tmp/volume/tree-android-fork"; fi
    mkdir -p "$tree"
    echo keep > "$tree/.gclient"
    reject "$tree" "refusing to prepare non-empty checkout" "$BASH" "$build" --prepare-ci "$target" "$tmp/volume"
done
echo "Checkout guard tests passed"
