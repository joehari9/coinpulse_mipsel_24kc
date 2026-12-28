#!/bin/sh

. /usr/lib/opennds/theme_click-to-continue-basic.sh

title="WiFi Hotspot Koin"
userinfo="$title"

# Parameter tambahan yang dikirim melalui FAS.
additionalthemevars="action ajax"
fasvarlist="$fasvarlist $additionalthemevars"

ndscustomparams=""
ndscustomimages=""
ndscustomfiles=""
ndsparamlist="$ndsparamlist"

show_redirect_loader() {
    loader_title="${1:-Berhasil terhubung}"
    loader_message="${2:-Menghubungkan ke internet...}"
    cat <<HTML
<!DOCTYPE html>
<html lang="id">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta http-equiv="Cache-Control" content="no-cache, no-store, must-revalidate">
<link rel="stylesheet" type="text/css" href="$gatewayurl/loader.css">
<title>Menghubungkan...</title>
<script>
setTimeout(function () {
    window.location.replace("http://$gatewayfqdn/?$randquery");
}, 500);
</script>
</head>
<body>
<div class="loader-box">
    <div class="spinner"></div>
    <h3>$loader_title</h3>
    <p>$loader_message</p>
</div>
</body>
</html>
HTML
}

payment_ack() {
    PAYMENT_ACK_SUCCESS="false"

    [ -n "$clientip" ] || return 1
    [ -n "$clientmac" ] || return 1

    for attempt in 1 2 3; do
        ACK_RESPONSE=$(
            /usr/bin/socket-test ACK "$clientip" "$clientmac" 2>/dev/null
        )

        ACK_SUCCESS=$(
            printf '%s' "$ACK_RESPONSE" |
            jsonfilter -e '@.success' 2>/dev/null
        )

        if [ "$ACK_SUCCESS" = "true" ]; then
            PAYMENT_ACK_SUCCESS="true"
            return 0
        fi

        [ "$attempt" -lt 3 ] && sleep 1
    done

    return 1
}

payment_client_is_authenticated() {
    [ -n "$clientmac" ] || return 1

    CLIENT_STATE_JSON=$(
        "${NDSCTL:-/usr/bin/ndsctl}" json "$clientmac" 2>/dev/null
    ) || return 1

    CLIENT_STATE=$(
        printf '%s' "$CLIENT_STATE_JSON" |
        jsonfilter -e '@.state' 2>/dev/null
    )
    [ "$CLIENT_STATE" = "Authenticated" ] || return 1

    # Status Authenticated saja belum membuktikan autentikasi berasal dari
    # COMMIT ini. session_start harus sama atau lebih baru dari committed_at.
    CLIENT_SESSION_START=$(
        printf '%s' "$CLIENT_STATE_JSON" |
        jsonfilter -e '@.session_start' 2>/dev/null
    )

    case "$PAYMENT_COMMITTED_AT" in
        ''|*[!0-9]*) return 1 ;;
    esac
    case "$CLIENT_SESSION_START" in
        ''|*[!0-9]*) return 1 ;;
    esac

    [ "$CLIENT_SESSION_START" -ge "$PAYMENT_COMMITTED_AT" ]
}

landing_page() {
    originurl=$(printf "${originurl//%/\\x}")
    gatewayurl=$(printf "${gatewayurl//%/\\x}")

    configure_log_location

    if [ ! -r "$mountpoint/ndscids/ndsinfo" ]; then
        show_redirect_loader "Informasi gateway tidak tersedia" "Kembali ke halaman hotspot..."
        exit 0
    fi

    . "$mountpoint/ndscids/ndsinfo"

    if ! payment_status; then
        show_redirect_loader "Status pembayaran belum tersedia" "Kembali ke halaman hotspot..."
        exit 0
    fi

    # Hanya COMMIT yang belum di-ACK boleh meneruskan autentikasi.
    # committed=2 berarti pembayaran ini sudah pernah dipakai.
    case "$PAYMENT_COMMITTED" in
        1) ;;
        *)
            show_redirect_loader "Pembayaran sudah selesai atau belum diproses" "Kembali ke halaman hotspot..."
            exit 0
            ;;
    esac

    case "$PAYMENT_PAID_AMOUNT" in
        ''|*[!0-9]*)
            show_redirect_loader "Data pembayaran tidak valid" "Kembali ke halaman hotspot..."
            exit 0
            ;;
    esac

    if [ "$PAYMENT_PAID_AMOUNT" -le 0 ] ||
       [ $((PAYMENT_PAID_AMOUNT % 500)) -ne 0 ]; then
        show_redirect_loader "Nominal pembayaran tidak valid" "Kembali ke halaman hotspot..."
        exit 0
    fi

    session_length=$((PAYMENT_PAID_AMOUNT / 500 * 30))
    if [ "$session_length" -le 0 ]; then
        show_redirect_loader "Durasi pembayaran tidak valid" "Kembali ke halaman hotspot..."
        exit 0
    fi

    quotas="$session_length $upload_rate $download_rate $upload_quota $download_quota"

    # Klien yang sudah authenticated tidak perlu menjalankan ndsctl auth lagi.
    # Lewati auth_log agar ACK yang tertunda dapat dicoba ulang dengan aman.
    if payment_client_is_authenticated; then
        ndsstatus="authenticated"
    else
        auth_log
    fi

    if [ "$ndsstatus" = "authenticated" ]; then
        if [ "$PAYMENT_COMMITTED" = "1" ]; then
            if payment_ack; then
                show_redirect_loader "Internet berhasil diaktifkan" "Pembayaran berhasil dikonfirmasi. Menyiapkan koneksi internet..."
            else
                show_redirect_loader "Internet berhasil diaktifkan" "Autentikasi berhasil. Konfirmasi pembayaran masih menunggu penyelesaian."
            fi
        else
            show_redirect_loader "Internet berhasil diaktifkan" "Menyiapkan koneksi internet..."
        fi
    else
        # COMMIT tetap tersimpan. Tombol yang sama dapat dicoba kembali:
        # auth_log untuk klien preauthenticated, atau ACK ulang jika sudah authenticated.
        show_redirect_loader "Login belum berhasil" "Silakan coba hubungkan kembali..."
    fi
    exit 0
}

generate_splash_sequence() {
    # Semua endpoint AJAX mengembalikan JSON saja.
    if [ "$ajax" = "1" ]; then
        case "$action" in
            start)
                if ! payment_start; then
                    case "$PAYMENT_START_RESULT" in
                        busy) printf '{"success":false,"error":"busy"}\n' ;;
                        committed) printf '{"success":false,"error":"committed"}\n' ;;
                        *) printf '{"success":false,"error":"start_failed"}\n' ;;
                    esac
                    return
                fi
                if ! payment_status || [ "$PAYMENT_ACTIVE" != "1" ]; then
                    printf '{"success":false,"error":"payment_status"}\n'
                    return
                fi
                NOW=$(date +%s)
                REMAINING=$((PAYMENT_DEADLINE - NOW))
                [ "$REMAINING" -lt 0 ] && REMAINING=0
                printf '{"success":true,"active":1,"balance":%s,"remaining":%s,"committed":0,"paid_amount":0}\n' \
                    "$PAYMENT_BALANCE" "$REMAINING"
                return
                ;;
            status)
                if ! payment_status; then
                    printf '{"success":false,"error":"owner_mismatch"}\n'
                    return
                fi
                NOW=$(date +%s)
                REMAINING=0
                if [ "$PAYMENT_ACTIVE" = "1" ]; then
                    REMAINING=$((PAYMENT_DEADLINE - NOW))
                    [ "$REMAINING" -lt 0 ] && REMAINING=0
                fi
                printf '{"success":true,"active":%s,"balance":%s,"remaining":%s,"committed":%s,"paid_amount":%s}\n' \
                    "$PAYMENT_ACTIVE" "$PAYMENT_BALANCE" "$REMAINING" \
                    "$PAYMENT_COMMITTED" "$PAYMENT_PAID_AMOUNT"
                return
                ;;
            pay)
                if payment_commit; then
                    printf '{"success":true,"paid_amount":%s,"duration_minutes":%s}\n' \
                        "$PAYMENT_PAID_AMOUNT" "$PAYMENT_DURATION_MINUTES"
                else
                    printf '{"success":false,"error":"commit_failed"}\n'
                fi
                return
                ;;
            cancel)
                if [ -z "$clientip" ] || [ -z "$clientmac" ]; then
                    printf '{"success":false,"error":"invalid_identity"}\n'
                    return
                fi
                CANCEL_RESPONSE=$(
                    /usr/bin/socket-test CANCEL "$clientip" "$clientmac" 2>/dev/null
                )
                CANCEL_SUCCESS=$(printf '%s' "$CANCEL_RESPONSE" | jsonfilter -e '@.success' 2>/dev/null)
                CANCEL_ERROR=$(printf '%s' "$CANCEL_RESPONSE" | jsonfilter -e '@.error' 2>/dev/null)
                if [ "$CANCEL_SUCCESS" = "true" ] || [ "$CANCEL_ERROR" = "no_active_session" ]; then
                    printf '{"success":true,"action":"cancelled"}\n'
                else
                    printf '{"success":false,"error":"cancel_failed"}\n'
                fi
                return
                ;;
            *)
                printf '{"success":false,"error":"unknown_action"}\n'
                return
                ;;
        esac
    fi

    # Form HUBUNGKAN INTERNET tetap memakai alur continue bawaan tema baru.
    if [ "$continue" = "clicked" ]; then
        landing_page
        return
    fi

    gatewayurl=$(printf "${gatewayurl//%/\\x}")

    # Deteksi sesi milik klien ini saat halaman dibuka ulang.
    SESSION_VISIBLE=0
    PAYMENT_ACTIVE=0
    PAYMENT_BALANCE=0
    PAYMENT_DEADLINE=0
    PAYMENT_COMMITTED=0
    PAYMENT_PAID_AMOUNT=0
    if payment_status; then
        case "$PAYMENT_ACTIVE:$PAYMENT_COMMITTED" in
            1:0|0:1) SESSION_VISIBLE=1 ;;
        esac
    fi

    NOW=$(date +%s)
    REMAINING=0
    if [ "$PAYMENT_ACTIVE" = "1" ]; then
        REMAINING=$((PAYMENT_DEADLINE - NOW))
        [ "$REMAINING" -lt 0 ] && REMAINING=0
    fi

    echo '<!DOCTYPE html>
<html lang="id">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta http-equiv="Cache-Control" content="no-cache, no-store, must-revalidate">
<title>WiFi Hotspot</title>
<link rel="stylesheet" type="text/css" href="'"$gatewayurl"'/login.css">
<script src="'"$gatewayurl"'/koin.js" defer></script>
</head>
<body>
<div class="container">
<h2>WiFi Hotspot</h2>'

    if [ "$SESSION_VISIBLE" != "1" ]; then
        echo '<div id="startPanel">
<p>Selamat datang! Mulai sesi untuk memasukkan koin.</p>
<form id="startForm" action="/opennds_preauth/" method="get">
<input type="hidden" name="fas" value="'"$fas"'">
<button type="submit">MASUKKAN KOIN</button>
</form>
<p id="startMessage" aria-live="polite"></p>
</div>'
    fi

    if [ "$SESSION_VISIBLE" = "1" ]; then
        echo '<div id="sessionPanel">'
    else
        echo '<div id="sessionPanel" style="display:none">'
    fi

    if [ "$PAYMENT_COMMITTED" = "1" ]; then
        echo '<h3>Nominal koin: Rp <span id="saldo">'"$PAYMENT_PAID_AMOUNT"'</span></h3>'
        echo '<p id="sessionInfo">Pembayaran tersimpan. Tekan HUBUNGKAN INTERNET untuk melanjutkan.</p>'
    else
        echo '<h3>Saldo: Rp <span id="saldo">'"$PAYMENT_BALANCE"'</span></h3>'
        echo '<p id="countdownRow" style="display:none">Sisa waktu memasukkan koin: <span id="countdown" data-deadline="'"$PAYMENT_DEADLINE"'" data-server-now="'"$NOW"'">'"$REMAINING"'</span> detik</p>'
    fi

    echo '<p id="ajaxMessage" aria-live="polite"></p>
<form id="refreshForm" action="/opennds_preauth/" method="get" style="display:none">
<input type="hidden" name="fas" value="'"$fas"'">
</form>
<form id="connectForm" action="/opennds_preauth/" method="get">
<input type="hidden" name="fas" value="'"$fas"'">
<input type="hidden" name="continue" value="clicked">
<input type="hidden" name="landing" value="yes">'

    if { [ "$PAYMENT_ACTIVE" = "1" ] && [ "$PAYMENT_BALANCE" -gt 0 ]; } ||
       [ "$PAYMENT_COMMITTED" = "1" ]; then
        echo '<button type="submit" id="connectButton">HUBUNGKAN INTERNET</button>'
    else
        echo '<button type="submit" id="connectButton" style="display:none">HUBUNGKAN INTERNET</button>'
    fi
    echo '</form>'

    if [ "$PAYMENT_ACTIVE" = "1" ] && [ "$PAYMENT_COMMITTED" = "0" ]; then
        echo '<button type="button" id="cancelButton">BATAL</button>'
    else
        echo '<button type="button" id="cancelButton" style="display:none">BATAL</button>'
    fi

    echo '</div>
<div class="footer">Hotspot Koin Mini</div>
</div>
</body>
</html>'
}

payment_start() {
    PAYMENT_START_RESULT="error"

    [ -n "$clientip" ] || return 1
    [ -n "$clientmac" ] || return 1

    # Periksa status sesi terlebih dahulu
    PAYMENT_RESPONSE=$(
        /usr/bin/socket-test STATUS 2>/dev/null
    ) || return 1

    PAYMENT_SUCCESS=$(
        printf '%s' "$PAYMENT_RESPONSE" |
        jsonfilter -e '@.success' 2>/dev/null
    )

    [ "$PAYMENT_SUCCESS" = "true" ] || return 1

    PAYMENT_ACTIVE=$(
        printf '%s' "$PAYMENT_RESPONSE" |
        jsonfilter -e '@.active' 2>/dev/null
    )

    PAYMENT_OWNER_IP=$(
        printf '%s' "$PAYMENT_RESPONSE" |
        jsonfilter -e '@.owner_ip' 2>/dev/null
    )

    PAYMENT_OWNER_MAC=$(
        printf '%s' "$PAYMENT_RESPONSE" |
        jsonfilter -e '@.owner_mac' 2>/dev/null
    )

    PAYMENT_COMMITTED=$(
        printf '%s' "$PAYMENT_RESPONSE" |
        jsonfilter -e '@.committed' 2>/dev/null
    )

    # Validasi status backend
    case "$PAYMENT_COMMITTED" in
        0|1|2) ;;
        *) return 1 ;;
    esac
    case "$PAYMENT_ACTIVE" in
        0|1) ;;
        *) return 1 ;;
    esac

    # Jika sesi aktif, periksa pemiliknya
    if [ "$PAYMENT_ACTIVE" = "1" ]; then
        if [ "$PAYMENT_OWNER_IP" = "$clientip" ] &&
           [ "$(printf '%s' "$PAYMENT_OWNER_MAC" | tr 'A-F' 'a-f')" = "$(printf '%s' "$clientmac" | tr 'A-F' 'a-f')" ]; then
            PAYMENT_START_RESULT="owned"
            return 0
        fi

        PAYMENT_START_RESULT="busy"
        return 1
    fi

    # COMMIT yang belum mendapat ACK berarti sistem masih sibuk
    if [ "$PAYMENT_COMMITTED" = "1" ]; then
        PAYMENT_START_RESULT="busy"
        return 1
    fi

    # Minta sesi baru kepada paymentd
    PAYMENT_RESPONSE=$(
        /usr/bin/socket-test START "$clientip" "$clientmac" 2>/dev/null
    ) || return 1

    PAYMENT_SUCCESS=$(
        printf '%s' "$PAYMENT_RESPONSE" |
        jsonfilter -e '@.success' 2>/dev/null
    )

    if [ "$PAYMENT_SUCCESS" = "true" ]; then
        PAYMENT_START_ACTION=$(
            printf '%s' "$PAYMENT_RESPONSE" |
            jsonfilter -e '@.action' 2>/dev/null
        )

        case "$PAYMENT_START_ACTION" in
            started)
                PAYMENT_START_RESULT="started"
                return 0
                ;;
            resumed)
                PAYMENT_START_RESULT="owned"
                return 0
                ;;
            *)
                return 1
                ;;
        esac
    fi

    # Tangani kondisi balapan: klien lain lebih dahulu mendapat sesi
    PAYMENT_START_ERROR=$(
        printf '%s' "$PAYMENT_RESPONSE" |
        jsonfilter -e '@.error' 2>/dev/null
    )

    if [ "$PAYMENT_START_ERROR" = "session_busy" ]; then
        PAYMENT_START_RESULT="busy"
    fi

    return 1
}

payment_status() {
    [ -n "$clientip" ] || return 1
    [ -n "$clientmac" ] || return 1
    PAYMENT_RESPONSE=$(
        /usr/bin/socket-test STATUS 2>/dev/null
    ) || return 1

    PAYMENT_SUCCESS=$(
        printf '%s' "$PAYMENT_RESPONSE" |
        jsonfilter -e '@.success' 2>/dev/null
    )

    [ "$PAYMENT_SUCCESS" = "true" ] || return 1

    PAYMENT_OWNER_IP=$(
        printf '%s' "$PAYMENT_RESPONSE" |
        jsonfilter -e '@.owner_ip' 2>/dev/null
    )

    PAYMENT_OWNER_MAC=$(
        printf '%s' "$PAYMENT_RESPONSE" |
        jsonfilter -e '@.owner_mac' 2>/dev/null
    )

    [ "$PAYMENT_OWNER_IP" = "$clientip" ] || return 1
    [ "$(printf "%s" "$PAYMENT_OWNER_MAC" | tr "A-F" "a-f")" = "$(printf "%s" "$clientmac" | tr "A-F" "a-f")" ] || return 1

    PAYMENT_ACTIVE=$(
        printf '%s' "$PAYMENT_RESPONSE" |
        jsonfilter -e '@.active' 2>/dev/null
    )

    PAYMENT_BALANCE=$(
        printf '%s' "$PAYMENT_RESPONSE" |
        jsonfilter -e '@.balance' 2>/dev/null
    )

    PAYMENT_DEADLINE=$(
        printf '%s' "$PAYMENT_RESPONSE" |
        jsonfilter -e '@.coin_deadline' 2>/dev/null
    )

    PAYMENT_COMMITTED=$(
        printf '%s' "$PAYMENT_RESPONSE" |
        jsonfilter -e '@.committed' 2>/dev/null
    )

    PAYMENT_PAID_AMOUNT=$(
        printf '%s' "$PAYMENT_RESPONSE" |
        jsonfilter -e '@.paid_amount' 2>/dev/null
    )

    PAYMENT_COMMITTED_AT=$(
        printf '%s' "$PAYMENT_RESPONSE" |
        jsonfilter -e '@.committed_at' 2>/dev/null
    )

    PAYMENT_EXPIRES_AT=$(
        printf '%s' "$PAYMENT_RESPONSE" |
        jsonfilter -e '@.expires_at' 2>/dev/null
    )

    return 0
}

payment_commit() {
    [ -n "$clientip" ] || return 1
    [ -n "$clientmac" ] || return 1

    PAYMENT_RESPONSE=$(
        /usr/bin/socket-test COMMIT "$clientip" "$clientmac" 2>/dev/null
    ) || return 1

    PAYMENT_SUCCESS=$(
        printf '%s' "$PAYMENT_RESPONSE" |
        jsonfilter -e '@.success' 2>/dev/null
    )

    [ "$PAYMENT_SUCCESS" = "true" ] || return 1

    PAYMENT_COMMITTED=$(
        printf '%s' "$PAYMENT_RESPONSE" |
        jsonfilter -e '@.committed' 2>/dev/null
    )

    # Retry hanya sah selama COMMIT masih menunggu ACK.
    # Respons idempoten committed=2 tidak boleh memulai autentikasi ulang.
    [ "$PAYMENT_COMMITTED" = "1" ] || return 1

    PAYMENT_PAID_AMOUNT=$(
        printf '%s' "$PAYMENT_RESPONSE" |
        jsonfilter -e '@.paid_amount' 2>/dev/null
    )

    PAYMENT_DURATION_MINUTES=$(
        printf '%s' "$PAYMENT_RESPONSE" |
        jsonfilter -e '@.duration_minutes' 2>/dev/null
    )

    # Pastikan nominal dan durasi berupa angka positif
    case "$PAYMENT_PAID_AMOUNT" in
        ''|*[!0-9]*) return 1 ;;
    esac

    case "$PAYMENT_DURATION_MINUTES" in
        ''|*[!0-9]*) return 1 ;;
    esac

    [ "$PAYMENT_PAID_AMOUNT" -gt 0 ] || return 1
    [ "$PAYMENT_DURATION_MINUTES" -gt 0 ] || return 1

    # Cocokkan nominal dengan durasi tarif
    [ $((PAYMENT_PAID_AMOUNT % 500)) -eq 0 ] || return 1
    [ $((PAYMENT_DURATION_MINUTES % 30)) -eq 0 ] || return 1
    [ $((PAYMENT_PAID_AMOUNT / 500)) -eq $((PAYMENT_DURATION_MINUTES / 30)) ] || return 1

    return 0
}


check_authenticated() {
    if [ "$status" = "authenticated" ]; then
        show_redirect_loader
        exit 0
    fi
}
