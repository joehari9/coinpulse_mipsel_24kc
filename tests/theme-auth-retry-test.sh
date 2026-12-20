#!/bin/sh
# Isolated tests for matching openNDS authentication to the committed payment.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT HUP INT TERM
BIN="$TMP/bin"
mkdir -p "$BIN"

cat > "$BIN/ndsctl" <<'EOF'
#!/bin/sh
[ "$1" = "json" ] || exit 2
[ "$2" = "AA:BB:CC:DD:EE:FF" ] || exit 2
cat "$MOCK_NDS_JSON"
EOF

cat > "$BIN/jsonfilter" <<'EOF'
#!/bin/sh
set -eu
[ "$1" = "-e" ] || exit 2
case "$2" in
    @.state) jq -r '.state // empty' ;;
    @.session_start) jq -r '.session_start // empty' ;;
    *) exit 2 ;;
esac
EOF
chmod 0755 "$BIN/ndsctl" "$BIN/jsonfilter"

awk '
    /^payment_client_is_authenticated\(\) \{/ { capture = 1 }
    capture { print }
    capture && /^}/ { exit }
' "$ROOT/theme_wifi_koin.sh" > "$TMP/helper.sh"
. "$TMP/helper.sh"

export PATH="$BIN:$PATH"
export NDSCTL="$BIN/ndsctl"
clientmac="AA:BB:CC:DD:EE:FF"
PAYMENT_COMMITTED_AT=1800000000

check() {
    name=$1
    expected=$2
    json=$3
    printf '%s\n' "$json" > "$TMP/nds.json"
    MOCK_NDS_JSON="$TMP/nds.json"
    export MOCK_NDS_JSON
    if payment_client_is_authenticated; then actual=true; else actual=false; fi
    if [ "$actual" != "$expected" ]; then
        echo "FAIL: $name (expected $expected, got $actual)" >&2
        exit 1
    fi
    echo "PASS: $name"
}

check "authentication started at COMMIT timestamp is accepted" true \
    '{"state":"Authenticated","session_start":1800000000}'
check "authentication started after COMMIT is accepted" true \
    '{"state":"Authenticated","session_start":1800000005}'
check "old authenticated session is not mistaken for this payment" false \
    '{"state":"Authenticated","session_start":1799999999}'
check "preauthenticated client is rejected" false \
    '{"state":"Preauthenticated","session_start":1800000005}'
check "missing session_start fails closed" false \
    '{"state":"Authenticated"}'
check "malformed session_start fails closed" false \
    '{"state":"Authenticated","session_start":"later"}'

PAYMENT_COMMITTED_AT=invalid
check "malformed committed_at fails closed" false \
    '{"state":"Authenticated","session_start":1800000005}'

echo "All authenticated-client ACK retry tests passed."
