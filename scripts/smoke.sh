#!/usr/bin/env bash
# Release smoke test: the server lifts its own entry point through the whole
# pipeline down to x86-64 assembly. Catches packages that build but cannot
# lift (e.g. a missing LLVM backend on a non-x86 host), which the lit suite
# does not cover in release builds (no Unicorn there).
#   scripts/smoke.sh PATH/TO/kraftwerk-server[.exe]
set -euo pipefail
server=$1

entry=$("$server" "$server" --tool=list_segments | awk '/^entry/ { sub(",", "", $2); print $2 }')
if [ -z "$entry" ]; then
  echo "smoke: no entry point reported for $server" >&2
  exit 1
fi

out=$("$server" "$server" --tool=lift --tool-args="{\"addr\":\"$entry\",\"view\":\"asm\"}" 2>&1)
if ! grep -q 'intel_syntax' <<<"$out" || grep -q '^error:' <<<"$out"; then
  echo "smoke: lifting the entry point $entry failed:" >&2
  head -20 <<<"$out" >&2
  exit 1
fi
echo "smoke: lifted entry point $entry to x86-64 assembly"

# The release must not LINK libunicorn (GPL-2.0); emulation dlopens a libunicorn
# the user installs. The dlopen names are strings in the binary, so check the
# real load-time dependencies, not strings. (Windows import table not checked
# here; build.ps1 excludes unicorn.dll from the package.)
case "$(uname -s)" in
  Linux) deps=$( (ldd "$server" 2>/dev/null) || true ) ;;
  Darwin) deps=$( (otool -L "$server" 2>/dev/null) || true ) ;;
  *) deps="" ;;
esac
if printf '%s' "$deps" | grep -qi unicorn; then
  echo "smoke: $server links libunicorn; the release must load it at runtime, not link it" >&2
  exit 1
fi
echo "smoke: no libunicorn in load-time dependencies (GPL-free)"
