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

# Treat dangling symlinks as existing paths too. Never provision through
# a redirected parent directory or replace an unexpected symlink.
path_present() {
    [ -e "$1" ] || [ -L "$1" ]
}

[ ! -L /etc/coinpulse ] ||
    fail "/etc/coinpulse adalah symlink; provisioning dibatalkan."
if [ -e /etc/coinpulse ] && [ ! -d /etc/coinpulse ]; then
    fail "/etc/coinpulse bukan direktori."
fi

[ ! -L "$DATA_DIR" ] ||
    fail "$DATA_DIR adalah symlink; provisioning dibatalkan."
if [ -e "$DATA_DIR" ] && [ ! -d "$DATA_DIR" ]; then
    fail "$DATA_DIR bukan direktori."
fi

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
    ! path_present "$legacy" ||
        fail "data lama ditemukan: $legacy. Perlu audit/migrasi manual; tidak ada file yang diubah."
done

if path_present "$MARKER"; then
    [ -f "$MARKER" ] && [ ! -L "$MARKER" ] ||
        fail "marker provisioning bukan file reguler yang aman."
    for required in "$STATE_FILE" "$SEQ_FILE" "$EVENT_FILE" "$EVENT_LOCK" "$STATE_LOCK"; do
        [ -f "$required" ] && [ ! -L "$required" ] ||
            fail "marker provisioning ada tetapi file wajib hilang/tidak reguler: $required"
    done

    # Verifikasi state masih merupakan JSON yang dapat diparse dan memiliki
    # seluruh field skema. Nilai transaksi tetap menjadi wewenang paymentd.
    command -v jsonfilter >/dev/null 2>&1 ||
        fail "jsonfilter tidak tersedia; tidak bisa memvalidasi state lama."
    for field in active balance last_event_id started_at expires_at coin_deadline owner_ip owner_mac committed paid_amount committed_at; do
        field_value=$(jsonfilter -i "$STATE_FILE" -e "@.$field" 2>/dev/null) ||
            fail "state tidak valid atau field $field tidak dapat dibaca."
        [ -n "$field_value" ] ||
            fail "field state $field kosong/hilang; perlu audit manual."
    done

    sequence_value=$(cat "$SEQ_FILE") ||
        fail "sequence tidak dapat dibaca."
    case "$sequence_value" in
        ''|*[!0-9]*)
            fail "sequence kosong atau berisi karakter non-digit; perlu audit manual."
            ;;
    esac
    [ "$(wc -l < "$SEQ_FILE")" -eq 1 ] ||
        fail "sequence harus tepat satu baris; perlu audit manual."

    echo "CoinPulse data sudah diprovisikan dan pemeriksaan dasar lulus; tidak ada perubahan."
    exit 0
fi

for existing in "$STATE_FILE" "$SEQ_FILE" "$EVENT_FILE" \
                "$EVENT_LOCK" "$STATE_LOCK" \
                "$DATA_DIR/coin-events.pending" "$DATA_DIR/coin-events.bad" "$MARKER"; do
    ! path_present "$existing" ||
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

# Never overwrite or clean up leftovers from an earlier interrupted run.
for temporary in "$tmp_state" "$tmp_seq" "$tmp_event" \
                 "$tmp_event_lock" "$tmp_state_lock" "$tmp_marker"; do
    ! path_present "$temporary" ||
        fail "file sementara sudah ada: $temporary. Audit manual diperlukan."
done

cleanup() {
    rm -f "$tmp_state" "$tmp_seq" "$tmp_event" \
          "$tmp_event_lock" "$tmp_state_lock" "$tmp_marker"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

# Shell noclobber uses exclusive creation for the following redirections.
# This closes the check-then-open window: a raced-in file or symlink is not followed.
set -C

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
