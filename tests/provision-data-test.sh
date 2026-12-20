#!/bin/sh
# Isolated provisioning tests. All data lives under a temporary directory.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
PROVISION="$ROOT/package/provision-data.sh"
TMP=$(mktemp -d)
trap 'sudo rm -rf "$TMP"' EXIT HUP INT TERM
BIN="$TMP/bin"
mkdir -p "$BIN"

# Isolate daemon detection so tests can simulate a live process safely.
cat > "$BIN/pidof" <<'EOF'
#!/bin/sh
[ "${COINPULSE_TEST_RUNNING_DAEMON:-}" = "$1" ]
EOF
chmod 0755 "$BIN/pidof"

# The production script uses OpenWrt jsonfilter. Adapt only that read-only
# validation command to jq for this Ubuntu host test.
cat > "$BIN/jsonfilter" <<'EOF'
#!/bin/sh
set -eu
file=
expr=
while [ "$#" -gt 0 ]; do
    case "$1" in
        -i) file=$2; shift 2 ;;
        -e) expr=$2; shift 2 ;;
        *) exit 2 ;;
    esac
done
field=${expr#@.}
[ -n "$file" ] && [ -n "$field" ] || exit 2
jq -r --arg field "$field" '.[$field] // empty' "$file"
EOF
chmod 0755 "$BIN/jsonfilter"

run_ok() {
    data_dir=$1
    sudo env COINPULSE_DATA_DIR="$data_dir" COINPULSE_TEST_RUNNING_DAEMON="" PATH="$BIN:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin" sh "$PROVISION" >/dev/null
}
run_fail() {
    data_dir=$1
    if sudo env COINPULSE_DATA_DIR="$data_dir" COINPULSE_TEST_RUNNING_DAEMON="" PATH="$BIN:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin" sh "$PROVISION" >/dev/null 2>&1; then
        echo "FAIL: provisioning unexpectedly succeeded for $data_dir" >&2
        exit 1
    fi
}
pass() { echo "PASS: $1"; }

make_existing() {
    data_dir=$1
    mkdir -p "$data_dir"
    printf '%s\n' 'provisioned' > "$data_dir/.provisioned"
    printf '%s\n' '{"active":0,"balance":500,"last_event_id":12,"started_at":0,"expires_at":0,"coin_deadline":0,"owner_ip":"-","owner_mac":"-","committed":0,"paid_amount":0,"committed_at":0}' > "$data_dir/payment-session.json"
    printf '12\n' > "$data_dir/coin-event-seq"
    printf '%s\n' '{"id":13,"time":1700000000,"nominal":500,"pulsa":1}' > "$data_dir/coin-events.log"
    printf '%s\n' '{"id":14,"time":1700000001,"nominal":500,"pulsa":1}' > "$data_dir/coin-events.pending"
    printf '%s\n' '{"id":15,"time":1700000002,"nominal":500,"pulsa":1}' > "$data_dir/coin-events.bad"
    : > "$data_dir/coin-events.lock"
    : > "$data_dir/payment-state.lock"
    chmod 0600 "$data_dir"/*
    chmod 0600 "$data_dir/.provisioned"
}

snapshot() {
    data_dir=$1
    sudo sh -c 'cd "$1" && sha256sum .provisioned payment-session.json coin-event-seq coin-events.log coin-events.pending coin-events.bad coin-events.lock payment-state.lock' sh "$data_dir"
}

# Missing guard on a validated, already-provisioned installation is added
# without changing any existing transaction file.
D="$TMP/missing-guard/data"
make_existing "$D"
BEFORE=$(snapshot "$D")
run_ok "$D"
[ "$(sudo cat "$D/payment-state.guard")" = 'OPEN____' ]
[ "$(sudo stat -c '%a' "$D/payment-state.guard")" = 600 ]
[ "$BEFORE" = "$(snapshot "$D")" ]
pass "upgrade creates a private OPEN guard and preserves all existing transaction files"

# Existing OPEN and BLOCKED records must remain byte-for-byte unchanged.
for marker in OPEN____ BLOCKED_; do
    D="$TMP/guard-$marker/data"
    make_existing "$D"
    printf '%s' "$marker" > "$D/payment-state.guard"
    chmod 0600 "$D/payment-state.guard"
    GUARD_BEFORE=$(sudo sha256sum "$D/payment-state.guard")
    BEFORE=$(snapshot "$D")
    run_ok "$D"
    [ "$GUARD_BEFORE" = "$(sudo sha256sum "$D/payment-state.guard")" ]
    [ "$BEFORE" = "$(snapshot "$D")" ]
done
pass "existing OPEN and BLOCKED guards are preserved without rewriting transaction data"

# Existing installations are hardened to root-only metadata after validation.
D="$TMP/permissions/data"
make_existing "$D"
printf 'OPEN____' > "$D/payment-state.guard"
chmod 0644 "$D/payment-state.guard" "$D/payment-session.json" "$D/coin-events.pending"
chmod 0755 "$D"
run_ok "$D"
[ "$(sudo stat -c '%a:%U:%G' "$D")" = '700:root:root' ]
for protected in .provisioned payment-session.json coin-event-seq coin-events.log coin-events.pending coin-events.bad coin-events.lock payment-state.lock payment-state.guard; do
    [ "$(sudo stat -c '%a:%U:%G' "$D/$protected")" = '600:root:root' ]
done
pass "existing transaction directory and present files are hardened to root-only ownership and permissions"

# Optional queue symlinks and unexpected objects are rejected before metadata changes.
D="$TMP/pending-symlink/data"
make_existing "$D"
mv "$D/coin-events.pending" "$TMP/pending-original"
ln -s "$TMP/pending-original" "$D/coin-events.pending"
run_fail "$D"
[ -L "$D/coin-events.pending" ]
[ "$(sudo stat -c '%a' "$D")" = 755 ]
pass "optional pending-queue symlink is rejected without following it or changing directory metadata"

D="$TMP/bad-directory/data"
make_existing "$D"
rm "$D/coin-events.bad"
mkdir "$D/coin-events.bad"
run_fail "$D"
[ -d "$D/coin-events.bad" ]
[ "$(sudo stat -c '%a' "$D")" = 755 ]
pass "unexpected optional bad-queue directory is rejected before metadata changes"

# Unknown bytes and symlink guards must fail without modifying transaction data.
D="$TMP/malformed/data"
make_existing "$D"
printf 'UNKNOWN!' > "$D/payment-state.guard"
BEFORE=$(snapshot "$D")
GUARD_BEFORE=$(sudo sha256sum "$D/payment-state.guard")
run_fail "$D"
[ "$BEFORE" = "$(snapshot "$D")" ]
[ "$GUARD_BEFORE" = "$(sudo sha256sum "$D/payment-state.guard")" ]
pass "malformed guard fails closed and preserves all existing files"

D="$TMP/symlink/data"
make_existing "$D"
printf 'OPEN____' > "$TMP/outside-guard"
ln -s "$TMP/outside-guard" "$D/payment-state.guard"
BEFORE=$(snapshot "$D")
run_fail "$D"
[ "$BEFORE" = "$(snapshot "$D")" ]
[ -L "$D/payment-state.guard" ]
[ "$(sudo cat "$TMP/outside-guard")" = 'OPEN____' ]
pass "symlink guard is rejected without following or replacing its target"

# A pre-existing guard without the provisioning marker is ambiguous and must
# never be adopted as a fresh installation.
D="$TMP/unmarked/data"
mkdir -p "$D"
printf 'OPEN____' > "$D/payment-state.guard"
GUARD_BEFORE=$(sudo sha256sum "$D/payment-state.guard")
run_fail "$D"
[ "$GUARD_BEFORE" = "$(sudo sha256sum "$D/payment-state.guard")" ]
pass "unmarked pre-existing guard blocks first-time provisioning"

# An orphaned TX_LOW worker is just as unsafe as a live payment daemon:
# provisioning must not initialize or validate transaction data underneath it.
D="$TMP/tx-low-running/data"
run_fail_with_tx_low() {
    data_dir=$1
    if sudo env COINPULSE_DATA_DIR="$data_dir" COINPULSE_TEST_RUNNING_DAEMON="tx_low" PATH="$BIN:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin" sh "$PROVISION" >/dev/null 2>&1; then
        echo "FAIL: provisioning unexpectedly succeeded while tx_low was running" >&2
        exit 1
    fi
}
run_fail_with_tx_low "$D"
[ ! -e "$D" ]
pass "orphaned TX_LOW process blocks provisioning before any data directory is created"

# Fresh provisioning creates all initial records and the OPEN guard, but does
# not start any service.
D="$TMP/fresh/data"
run_ok "$D"
sudo test -f "$D/.provisioned"
[ "$(sudo cat "$D/payment-state.guard")" = 'OPEN____' ]
[ "$(sudo cat "$D/coin-event-seq")" = '0' ]
[ "$(sudo stat -c '%a' "$D/payment-state.guard")" = 600 ]
pass "fresh isolated provisioning creates the initial state and private OPEN guard"

echo "All provisioning host-side tests passed."
