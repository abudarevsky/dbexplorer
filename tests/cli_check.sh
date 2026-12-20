#!/bin/sh
# Verifies one command-line behaviour of the dbexplorer executable.
#
#   cli_check.sh <executable> <check>
#
# Checks run in an empty working directory created by the test, so anything the
# program leaves behind is detectable.
set -u

executable=$1
check=$2

base=${TESTDIR:-/tmp}
mkdir -p "$base" || exit 1
# Two directories: `work` is inspected and must stay empty, while `logs` holds
# the captured output and lives outside it.
work=$(mktemp -d "$base/dbexplorer_cli_XXXXXX") || exit 1
logs=$(mktemp -d "$base/dbexplorer_cli_logs_XXXXXX") || exit 1
trap 'rm -rf "$work" "$logs"' EXIT
cd "$work" || exit 1

case "$check" in
  help)
    "$executable" --help >"$logs"/stdout.txt 2>"$logs"/stderr.txt
    status=$?
    [ "$status" -eq 0 ] || { echo "--help must exit 0, got $status"; exit 1; }
    [ -s "$logs"/stdout.txt ] || { echo "--help must print usage"; exit 1; }
    [ -z "$(ls -A)" ] || { echo "--help must not create files"; exit 1; }
    "$executable" -h >"$logs"/stdout.txt 2>"$logs"/stderr.txt
    [ $? -eq 0 ] || { echo "-h must exit 0"; exit 1; }
    [ -z "$(ls -A)" ] || { echo "-h must not create files"; exit 1; }
    ;;
  bogus)
    "$executable" --not-an-option >"$logs"/stdout.txt 2>"$logs"/stderr.txt
    status=$?
    [ "$status" -eq 2 ] || { echo "an unknown option must exit 2, got $status"; exit 1; }
    [ -s "$logs"/stderr.txt ] || { echo "an unknown option must explain itself"; exit 1; }
    [ -z "$(ls -A)" ] || { echo "a usage error must not create files"; exit 1; }
    ;;
  missing)
    "$executable" >"$logs"/stdout.txt 2>"$logs"/stderr.txt
    status=$?
    [ "$status" -eq 2 ] || { echo "a missing database must exit 2, got $status"; exit 1; }
    [ -s "$logs"/stderr.txt ] || { echo "a missing database must print usage"; exit 1; }
    [ -z "$(ls -A)" ] || { echo "a missing database must not create files"; exit 1; }
    ;;
  extra)
    "$executable" one.db two.db >"$logs"/stdout.txt 2>"$logs"/stderr.txt
    status=$?
    [ "$status" -eq 2 ] || { echo "two databases must exit 2, got $status"; exit 1; }
    [ -z "$(ls -A)" ] || { echo "two databases must not create files"; exit 1; }
    ;;
  *)
    echo "unknown check: $check"
    exit 1
    ;;
esac
exit 0
