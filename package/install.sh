#!/bin/sh
# Hotspot Koin Mini - installer for the new-router package.
# This script installs files only. It does NOT enable or start services.

set -eu

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
PACKAGE_ROOT="$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)"
BACKUP_DIR="/root/backup-hotspot-koin-$(date +%Y%m%d-%H%M%S)"

BIN_DIR="$PACKAGE_ROOT/usr/bin"
INIT_DIR="$PACKAGE_ROOT/etc/init.d"
ROOT_DIR="$PACKAGE_ROOT/root"

[ "$(id -u)" = "0" ] || {
    echo "ERROR: jalankan sebagai root."
    exit 1
}

for name in koin paymentd socket-test tx_low statusd; do
    [ -x "$BIN_DIR/$name" ] || {
        echo "ERROR: binary tidak ditemukan/executable: $BIN_DIR/$name"
        exit 1
    }
done

for name in statusd sse-paymentd paymentd; do
    [ -f "$INIT_DIR/$name" ] || {
        echo "ERROR: init script tidak ditemukan: $INIT_DIR/$name"
        exit 1
    }
done

[ -r "$ROOT_DIR/sse-server-paymentd.lua" ] || {
    echo "ERROR: SSE Lua script tidak ditemukan."
    exit 1
}

mkdir -p "$BACKUP_DIR"
for name in koin paymentd socket-test tx_low statusd; do
    if [ -e "/usr/bin/$name" ]; then
        cp -p "/usr/bin/$name" "$BACKUP_DIR/$name"
    fi
done
for name in statusd sse-paymentd paymentd; do
    if [ -e "/etc/init.d/$name" ]; then
        cp -p "/etc/init.d/$name" "$BACKUP_DIR/init-$name"
    fi
done
if [ -e /root/sse-server-paymentd.lua ]; then
    cp -p /root/sse-server-paymentd.lua "$BACKUP_DIR/sse-server-paymentd.lua"
fi

for name in koin paymentd socket-test tx_low statusd; do
    install -m 0755 "$BIN_DIR/$name" "/usr/bin/$name"
done
for name in statusd sse-paymentd paymentd; do
    install -m 0755 "$INIT_DIR/$name" "/etc/init.d/$name"
done
install -m 0644 "$ROOT_DIR/sse-server-paymentd.lua" /root/sse-server-paymentd.lua

# Preserve any existing webroot content; create only if it does not exist.
mkdir -p /root/sse-webroot

echo "Instalasi file selesai."
echo "Backup: $BACKUP_DIR"
echo "Layanan TIDAK di-enable dan TIDAK dijalankan."
echo "Periksa konfigurasi alamat IP/port pada init.d/sse-paymentd sebelum aktivasi."
