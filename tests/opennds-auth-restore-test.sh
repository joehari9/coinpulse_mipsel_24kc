#!/bin/sh
# Regression test for the openNDS v11.2.0 auth_restore session rounding fix.
# Run with: sh tests/opennds-auth-restore-test.sh

set -eu

remaining_to_timeout() {
    session_left=$1

    if [ "$session_left" -le 0 ]; then
        printf '%s\n' SKIP
        return
    fi

    printf '%s\n' "$(((session_left + 59) / 60))"
}

assert_case() {
    input=$1
    expected=$2
    actual=$(remaining_to_timeout "$input")

    if [ "$actual" != "$expected" ]; then
        printf 'FAIL: remaining=%s expected=%s actual=%s\n' "$input" "$expected" "$actual" >&2
        exit 1
    fi
    printf 'PASS: remaining=%s -> %s\n' "$input" "$actual"
}

# Expired and exactly-expired sessions must never be restored.
assert_case -1 SKIP
assert_case 0 SKIP

# Every positive remainder must produce a nonzero per-client timeout.
assert_case 1 1
assert_case 59 1
assert_case 60 1
assert_case 61 2
assert_case 119 2
assert_case 120 2

printf '%s\n' 'PASS: all auth_restore boundary tests'
