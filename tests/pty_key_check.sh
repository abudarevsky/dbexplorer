#!/bin/sh
# Pins the byte sequences the pty driver sends for each named key.
#
#   pty_key_check.sh <path to dbexplorer_pty_driver>
#
# The driver is the only thing that turns a key name into bytes, and a wrong
# sequence makes a scenario test something other than what its name claims (an
# F10 scenario that really sent an unusable escape proves nothing about F10).
# So the mapping is checked directly here, against the terminfo sequences a real
# terminal sends: F1-F4 are `ESC O <letter>`, F5-F12 are `ESC [ <code> ~`.
set -u

driver=${1:-}
if [ -z "$driver" ] || [ ! -x "$driver" ]; then
  echo "usage: pty_key_check.sh <path to dbexplorer_pty_driver>" >&2
  exit 2
fi

failures=0
check_key() {
  actual=$("$driver" --print-key "$1") || {
    echo "key $1: the driver refused to print it" >&2
    failures=$((failures + 1))
    return
  }
  if [ "$actual" != "$2" ]; then
    echo "key $1: sent $actual, expected $2" >&2
    failures=$((failures + 1))
  fi
}

# Control keys, as raw bytes.
check_key ctrlc 03
check_key ctrlz 1a
check_key esc 1b
check_key enter 0d
check_key tab 09
check_key backspace 7f
check_key up 1b5b41
check_key down 1b5b42
check_key right 1b5b43
check_key left 1b5b44

# Ctrl+letter, which the scenarios use to execute, save and discard.
check_key ctrla 01
check_key ctrle 05
check_key ctrlz 1a
check_key ctrls 13

# F1-F4: `ESC O P..S`.
check_key f1 1b4f50
check_key f2 1b4f51
check_key f3 1b4f52
check_key f4 1b4f53

# F5-F12: `ESC [ <code> ~` with terminfo's codes. F10 is 21; sending `ESC [ 0 ~`
# is a sequence no application can decode, which is how a previous version of
# this driver made its F10 scenario meaningless.
check_key f5 1b5b31357e
check_key f6 1b5b31377e
check_key f7 1b5b31387e
check_key f8 1b5b31397e
check_key f9 1b5b32307e
check_key f10 1b5b32317e
check_key f11 1b5b32337e
check_key f12 1b5b32347e

# Negative control: an unknown name must be refused rather than silently sending
# something arbitrary.
if "$driver" --print-key f13 >/dev/null 2>&1; then
  echo "key f13: the driver accepted an unsupported key" >&2
  failures=$((failures + 1))
fi

if [ "$failures" -ne 0 ]; then
  echo "pty_key_check.sh: $failures key mapping(s) wrong" >&2
  exit 1
fi
exit 0
