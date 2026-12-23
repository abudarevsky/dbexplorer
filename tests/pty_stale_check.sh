#!/bin/sh
# Only a failed fresh wait with STALE in the full transcript is a pass.
set -u
output=$("$@" 2>&1)
status=$?
if [ "$status" -eq 1 ] &&
   printf '%s\n' "$output" | grep -Fq 'step `wait:STALE`: never appeared after the last action' &&
   printf '%s\n' "$output" | grep -Eq '^transcript: READY0+STALE$'; then
  exit 0
fi
printf 'Expected rejection of stale output, got status %s:\n%s\n' "$status" "$output" >&2
exit 1
