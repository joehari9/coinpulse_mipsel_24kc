#!/bin/sh
# Explicit first-install provisioning for persistent CoinPulse transaction data.
# This script never migrates, overwrites, or deletes existing transaction files.
set -eu

DATA_DIR="/etc/coinpulse/data"
MARKER="$DATA_DIR/.provisioned"
STATE_FILE="$DATA_DIR/payment-session.json"
SEQ_FILE="$DATA_DIR/coin-event-seq"
EVENT_FILE="$DATA_DIR/coin-events.log"
EVENT_LOCK="$DATA_DIR/coin-events.lock"
STATE_LOCK="$DATA_DIR/payment-state.lock"

fail() {
    echo "ERROR: $*" >&2
    exit 1
}

[ "$(id -u)" = "0" ] || fail "jalankan sebagai root."

command -v pidof >/dev/null 2>&1 ||
    fail "pidof tidak tersedia; tidak bisa memastikan daemon berhenti."

for daemon in koin paymentd statusd; do
    if pidof "$daemon" >/dev/null 2>&1; then
        fail "daemon $daemon masih berjalan; hentikan melalui prosedur maintenance sebelum provisioning."
    fi
done

# Jangan abaikan data lama yang mungkin masih menunggu diproses.
for legacy in \
    /tmp/payment-session.json \
    /tmp/coin-events.log \
    /tmp/coin-events.pending \
    /tmp/coin-events.bad \
    /tmp/coin-event-seq; do
    [ ! -e "$legacy" ] ||
        fail "data lama ditemukan: $legacy. Perlu audit/migrasi manual; tidak ada file yang diubah."
done

if [ -e "$MARKER" ]; then
    for required in "$STATE_FILE" "$SEQ_FILE" "$EVENT_FILE" "$EVENT_LOCK" "$STATE_LOCK"; do
        [ -f "$required" ] ||
            fail "marker provisioning ada tetapi file wajib hilang: $required"
    done
    echo "CoinPulse data sudah diprovisikan; tidak ada perubahan."
    exit 0
fi

for existing in "$STATE_FILE" "$SEQ_FILE" "$EVENT_FILE" \
                "$EVENT_LOCK" "$STATE_LOCK" \
                "$DATA_DIR/coin-events.pending" "$DATA_DIR/coin-events.bad"; do
    [ ! -e "$existing" ] ||
        fail "file data sudah ada tanpa marker: $existing. Audit manual diperlukan."
done

umask 077
mkdir -p "$DATA_DIR"
chmod 0700 "$DATA_DIR"

tmp_state="$STATE_FILE.new"
tmp_seq="$SEQ_FILE.new"
tmp_event="$EVENT_FILE.new"
tmp_event_lock="$EVENT_LOCK.new"
tmp_state_lock="$STATE_LOCK.new"
tmp_marker="$MARKER.new"

cleanup() {
    rm -f "$tmp_state" "$tmp_seq" "$tmp_event" \
          "$tmp_event_lock" "$tmp_state_lock" "$tmp_marker"
}
trap cleanup EXIT HUP INT TERM

printf '%s\n' '{"active":0,"balance":0,"last_event_id":0,"started_at":0,"expires_at":0,"coin_deadline":0,"owner_ip":"-","owner_mac":"-","committed":0,"paid_amount":0,"committed_at":0}' > "$tmp_state"
printf '0\n' > "$tmp_seq"
: > "$tmp_event"
: > "$tmp_event_lock"
: > "$tmp_state_lock"

chmod 0600 "$tmp_state" "$tmp_seq" "$tmp_event" \
           "$tmp_event_lock" "$tmp_state_lock"

mv "$tmp_state" "$STATE_FILE"
mv "$tmp_seq" "$SEQ_FILE"
mv "$tmp_event" "$EVENT_FILE"
mv "$tmp_event_lock" "$EVENT_LOCK"
mv "$tmp_state_lock" "$STATE_LOCK"

# sync flushes the initial files and directory metadata on BusyBox systems.
sync
printf 'CoinPulse persistent data initialized\n' > "$tmp_marker"
chmod 0600 "$tmp_marker"
mv "$tmp_marker" "$MARKER"
sync
trap - EXIT HUP INT TERM

echo "CoinPulse data berhasil diprovisikan di $DATA_DIR."
echo "Saldo awal Rp0; event sequence awal 0."
echo "Layanan tidak dijalankan atau diaktifkan."
