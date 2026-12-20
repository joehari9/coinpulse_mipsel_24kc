#!/bin/sh
# Hotspot Koin Mini - installer for the new-router package.
# Installs files only. It does NOT enable or start services.
set -eu
umask 077
SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
PACKAGE_ROOT="$SCRIPT_DIR"
BACKUP_DIR="/root/backup-hotspot-koin-$(date +%Y%m%d-%H%M%S)"
BIN_DIR="$PACKAGE_ROOT/usr/bin"
INIT_DIR="$PACKAGE_ROOT/etc/init.d"
ROOT_DIR="$PACKAGE_ROOT/root"
PROVISION_SCRIPT="$PACKAGE_ROOT/provision-data.sh"
CONFIG_EXAMPLE="$PACKAGE_ROOT/koin.conf.example"

# Replace each destination atomically so a running daemon never sees
# its executable truncated by a direct cp into the live path.
atomic_copy() {
    source_file="$1"
    destination="$2"
    mode="$3"
    destination_dir="${destination%/*}"
    destination_name="${destination##*/}"

    if [ -d "$destination" ]; then
        echo "ERROR: tujuan adalah direktori, bukan file: $destination" >&2
        return 1
    fi

    stage_dir="$destination_dir/.${destination_name}.stage.${PPID}"

    # mkdir is exclusive: never copy through a pre-existing file or symlink.
    if ! mkdir "$stage_dir"; then
        echo "ERROR: direktori staging sudah ada/tidak dapat dibuat: $stage_dir" >&2
        return 1
    fi
    temporary="$stage_dir/$destination_name"

    if ! cp "$source_file" "$temporary"; then
        rm -rf "$stage_dir"
        return 1
    fi
    if ! chmod "$mode" "$temporary"; then
        rm -rf "$stage_dir"
        return 1
    fi
    if ! mv -f "$temporary" "$destination"; then
        rm -rf "$stage_dir"
        return 1
    fi
    rmdir "$stage_dir"
}

[ "$(id -u)" = "0" ] || { echo "ERROR: jalankan sebagai root."; exit 1; }

# Paymentd must remain stopped and disabled until its runtime audit is complete.
# Refuse installation rather than silently preserving an autostart link or
# replacing files underneath a running payment daemon.
command -v pidof >/dev/null 2>&1 || {
    echo "ERROR: pidof tidak tersedia; tidak bisa memastikan paymentd berhenti." >&2
    exit 1
}
if pidof paymentd >/dev/null 2>&1; then
    echo "ERROR: paymentd masih berjalan; instalasi dibatalkan." >&2
    exit 1
fi
for autostart in /etc/rc.d/S??paymentd; do
    if [ -L "$autostart" ]; then
        echo "ERROR: paymentd masih memiliki autostart ($autostart)." >&2
        echo "Nonaktifkan secara manual setelah memastikan kondisi sistem, lalu ulangi." >&2
        exit 1
    fi
done
# Do not let package setup follow a redirected persistent config directory.
if [ -L /etc/coinpulse ]; then
    echo "ERROR: /etc/coinpulse adalah symlink; instalasi dibatalkan." >&2
    exit 1
fi
if [ -e /etc/coinpulse ] && [ ! -d /etc/coinpulse ]; then
    echo "ERROR: /etc/coinpulse bukan direktori." >&2
    exit 1
fi
for name in koin paymentd socket-test tx_low statusd; do
    [ -x "$BIN_DIR/$name" ] || { echo "ERROR: binary tidak ditemukan/executable: $BIN_DIR/$name"; exit 1; }
done
for name in statusd sse-paymentd paymentd; do
    [ -f "$INIT_DIR/$name" ] || { echo "ERROR: init script tidak ditemukan: $INIT_DIR/$name"; exit 1; }
done
[ -r "$ROOT_DIR/sse-server-paymentd.lua" ] || { echo "ERROR: SSE Lua script tidak ditemukan."; exit 1; }
[ -r "$PROVISION_SCRIPT" ] || { echo "ERROR: provisioning script tidak ditemukan."; exit 1; }
[ -r "$CONFIG_EXAMPLE" ] || { echo "ERROR: contoh konfigurasi koin.conf tidak ditemukan."; exit 1; }

mkdir -p "$BACKUP_DIR"
for name in koin paymentd socket-test tx_low statusd; do
    if [ -e "/usr/bin/$name" ]; then cp -p "/usr/bin/$name" "$BACKUP_DIR/$name"; fi
done
for name in statusd sse-paymentd paymentd; do
    if [ -e "/etc/init.d/$name" ]; then cp -p "/etc/init.d/$name" "$BACKUP_DIR/init-$name"; fi
done
if [ -e /root/sse-server-paymentd.lua ]; then cp -p /root/sse-server-paymentd.lua "$BACKUP_DIR/sse-server-paymentd.lua"; fi
if [ -e /root/provision-coinpulse-data.sh ]; then cp -p /root/provision-coinpulse-data.sh "$BACKUP_DIR/provision-coinpulse-data.sh"; fi
if [ -e /etc/coinpulse/koin.conf.example ]; then cp -p /etc/coinpulse/koin.conf.example "$BACKUP_DIR/koin.conf.example"; fi

for name in koin paymentd socket-test tx_low statusd; do
    atomic_copy "$BIN_DIR/$name" "/usr/bin/$name" 0755
done
for name in statusd sse-paymentd paymentd; do
    atomic_copy "$INIT_DIR/$name" "/etc/init.d/$name" 0755
done
atomic_copy "$ROOT_DIR/sse-server-paymentd.lua" /root/sse-server-paymentd.lua 0644
atomic_copy "$PROVISION_SCRIPT" /root/provision-coinpulse-data.sh 0755
mkdir -p /etc/coinpulse
if [ ! -e /etc/coinpulse/koin.conf.example ]; then
    atomic_copy "$CONFIG_EXAMPLE" /etc/coinpulse/koin.conf.example 0600
fi

echo "Instalasi file selesai."
echo "Backup: $BACKUP_DIR"
echo "Layanan TIDAK di-enable dan TIDAK dijalankan."
echo "Contoh konfigurasi: /etc/coinpulse/koin.conf.example (tidak diaktifkan otomatis)."
echo "Buat /etc/coinpulse/koin.conf secara manual setelah menyesuaikan PORT."
echo "Provisioning data bersifat manual: sh /root/provision-coinpulse-data.sh"
echo "Periksa alamat IP/port pada init.d/sse-paymentd sebelum aktivasi."
