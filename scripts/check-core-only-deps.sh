#!/usr/bin/env bash
# Verify a configured-and-built core-only build directory (DBEXPLORER_BUILD_UI=OFF):
#
#   1. the expected artifacts exist — a missing artifact is a failure, never a
#      pass-by-absence;
#   2. the generated compile and link dependencies never mention ftxui. This
#      inspects what the build system actually generated (compile_commands.json
#      and the per-target link.txt files), not a blanket grep of the CMake
#      cache: the cache legitimately names ftxui in
#      CMAKE_DISABLE_FIND_PACKAGE_ftxui, so grepping it proves nothing;
#   3. no UI target was generated (no dbexplorer executable, no UI test binary).
#
# Used by .github/workflows/ci.yml after configure and build, and runnable
# locally the same way. Negative control (the check must fail when an expected
# artifact is missing) is documented in docs/development.md.
#
# Usage: scripts/check-core-only-deps.sh <build-dir>
set -eu

bd=${1:?usage: check-core-only-deps.sh <build-dir>}
if [ ! -d "$bd" ]; then
  echo "core-only dependency check: no such build directory: $bd" >&2
  exit 1
fi

fail() { echo "core-only dependency check: $*" >&2; exit 1; }

# --- 1. the configuration is the one being checked -------------------------
[ -f "$bd/CMakeCache.txt" ] || fail "not configured (no CMakeCache.txt in $bd)"
grep -q '^DBEXPLORER_BUILD_UI:BOOL=OFF$' "$bd/CMakeCache.txt" \
  || fail "$bd was not configured with DBEXPLORER_BUILD_UI=OFF"

# --- 2. the expected artifacts exist ---------------------------------------
# A check that runs before the build (or on a build that never happened) sees
# these missing and must fail; that is the difference between "verified" and
# "silently skipped".
for artifact in \
    libdbexplorer_core.a \
    dbexplorer_core_tests \
    dbexplorer_history_writer \
    CTestTestfile.cmake \
    compile_commands.json
do
  [ -e "$bd/$artifact" ] || fail "missing expected artifact: $bd/$artifact (was the build run?)"
done

# --- 3. no UI target was generated -----------------------------------------
for absent in dbexplorer dbexplorer_ui_tests; do
  [ ! -e "$bd/$absent" ] || fail "unexpected UI artifact in a core-only build: $bd/$absent"
done

# --- 4. the generated compile and link dependencies never mention ftxui ----
if grep -qi ftxui "$bd/compile_commands.json"; then
  fail "generated compile commands reference ftxui"
fi

link_files=$(find "$bd" -name link.txt -type f)
[ -n "$link_files" ] || fail "no generated link.txt files found; cannot verify link dependencies"
while IFS= read -r link_file; do
  if grep -qi ftxui "$link_file"; then
    fail "generated link line references ftxui: $link_file"
  fi
done <<< "$link_files"

echo "core-only dependency check: OK ($bd: $(echo "$link_files" | wc -l | tr -d ' ') link lines, compile commands clean)"
