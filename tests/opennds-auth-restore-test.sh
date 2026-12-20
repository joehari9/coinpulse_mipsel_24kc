#!/bin/sh
# Regression tests for openNDS v11.2.0 auth_restore.
# Run with: sh tests/opennds-auth-restore-test.sh [patched-libopennds.sh]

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
    printf 'PASS: boundary remaining=%s -> %s\n' "$input" "$actual"
}

assert_case -1 SKIP
assert_case 0 SKIP
assert_case 1 1
assert_case 59 1
assert_case 60 1
assert_case 61 2
assert_case 119 2
assert_case 120 2

# When a patched upstream library is supplied, execute its actual auth_restore()
# function with isolated filesystem and command stubs (never a live ndsctl).
lib=${1:-}
if [ -n "$lib" ]; then
    tmp=$(mktemp -d)
    trap 'rm -rf "$tmp"' EXIT HUP INT TERM
    mkdir -p "$tmp/bin" "$tmp/log" "$tmp/mount/ndscids/preemptive_auth"
    : > "$tmp/log/authlog.log"
    : > "$tmp/log/binauthlog.log"

    # Extract only the function under test from the patched upstream source.
    awk '/^auth_restore/ { copying=1 } copying { print } copying && /^}/ { exit }' "$lib" > "$tmp/auth_restore.sh"
    if ! grep -q '^auth_restore ()' "$tmp/auth_restore.sh"; then
        echo "FAIL: could not extract auth_restore() from $lib" >&2
        exit 1
    fi

    cat > "$tmp/bin/ndsctl" <<'STUB'
#!/bin/sh
case "$1" in
    b64decode) echo "02:00:00:00:00:01" ;;
    b64encode) echo "YXV0aF9yZXN0b3Jl" ;;
    *) echo "unexpected ndsctl invocation: $*" >&2; exit 90 ;;
esac
STUB
    cat > "$tmp/bin/date" <<'STUB'
#!/bin/sh
[ "$1" = "+%s" ] && { echo 100000; exit 0; }
exec /bin/date "$@"
STUB
    chmod +x "$tmp/bin/ndsctl" "$tmp/bin/date"

    # Supply only the surrounding openNDS functions used by auth_restore().
    configure_log_location() {
        logdir="$TEST_LOG/"
        mountpoint="$TEST_MOUNT"
    }
    get_option_from_config() { :; }
    sessiontimeout="" uploadquota="" downloadquota="" uploadrate="" downloadrate=""
    check_heartbeat() { dead=0; }
    get_list_from_config() { param=""; }

    PATH="$tmp/bin:$PATH"
    TEST_LOG="$tmp/log"
    TEST_MOUNT="$tmp/mount"
    export PATH TEST_LOG TEST_MOUNT
    . "$tmp/auth_restore.sh"

    run_restore_case() {
        remaining=$1
        expected=$2
        rm -f "$TEST_MOUNT"/ndscids/preemptive_auth/*
        printf 'YWJj=%s\n' "$((100000 + remaining))" > "$TEST_LOG/authlog.log"
        set +e
        auth_restore
        restore_rc=$?
        set -e
        [ "$restore_rc" -eq 0 ] || { echo "FAIL: auth_restore exited $restore_rc"; exit 1; }
        count=$(find "$TEST_MOUNT/ndscids/preemptive_auth" -type f | wc -l | tr -d ' ')
        if [ "$expected" = "SKIP" ]; then
            [ "$count" -eq 0 ] || { echo "FAIL: expired session created a preemptive auth entry"; exit 1; }
            echo "PASS: auth_restore skipped remaining=$remaining"
        else
            [ "$count" -eq 1 ] || { echo "FAIL: positive session did not create exactly one entry"; exit 1; }
            entry=$(cat "$TEST_MOUNT"/ndscids/preemptive_auth/*)
            case "$entry" in
                "02:00:00:00:00:01,$expected,"*) ;;
                *) echo "FAIL: expected ndsctl timeout $expected, got: $entry" >&2; exit 1 ;;
            esac
            echo "PASS: auth_restore queued timeout=$expected for remaining=$remaining"
        fi
    }

    run_restore_case -1 SKIP
    run_restore_case 0 SKIP
    run_restore_case 1 1
    run_restore_case 59 1
    run_restore_case 60 1
    run_restore_case 61 2
    run_restore_case 119 2
    run_restore_case 120 2
    echo "PASS: auth_restore integration-style tests"
fi

echo "PASS: all auth_restore regression tests"
