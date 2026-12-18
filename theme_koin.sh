#!/bin/sh

read_terms() {
	echo "
		<details style=\"font-size:0.85em; margin-top:1em;\">
			<summary>Syarat &amp; Ketentuan</summary>
			<p>Layanan internet ini disediakan apa adanya.
			Koin yang sudah dimasukkan tidak dapat dikembalikan
			setelah pembayaran diproses.</p>
			<p>Dilarang menggunakan jaringan untuk aktivitas ilegal.</p>
		</details>
	"
}

footer() {
	echo "
		<hr>
		<p style=\"font-size:0.8em; text-align:center; color:#777;\">
			Layanan Wi-Fi Koin
		</p>
	"
}

title="theme_koin"

# Variabel tambahan yang diterima dari FAS
additionalthemevars="action ajax"
fasvarlist="$fasvarlist $additionalthemevars"

# Informasi untuk log openNDS
userinfo="$title"

is_positive_integer() {
    case "$1" in
        ""|*[!0-9]*) return 1 ;;
    esac
    [ "$1" -gt 0 ] 2>/dev/null
}

page_footer() {
    echo '</div></div></body></html>'
}

generate_splash_sequence() {
    PAYMENT_ERROR=""
    
    # AJAX khusus untuk memulai sesi koin
    if [ "$ajax" = "1" ] && [ "$action" = "start" ]; then
        if payment_start; then
            case "$PAYMENT_START_RESULT" in
                started|owned) ;;
                *)
                    printf '{"success":false,"error":"start_failed"}\n'
                    return
                    ;;
            esac
        else
            case "$PAYMENT_START_RESULT" in
                busy)
                    printf '{"success":false,"error":"busy"}\n'
                    ;;
                *)
                    printf '{"success":false,"error":"start_failed"}\n'
                    ;;
            esac
            return
        fi

        # Ambil status terbaru sekaligus validasi pemilik sesi
        if ! payment_status; then
            printf '{"success":false,"error":"payment_status"}\n'
            return
        fi

        case "$PAYMENT_ACTIVE" in
            1) ;;
            *)
                printf '{"success":false,"error":"inactive"}\n'
                return
                ;;
        esac

        case "$PAYMENT_BALANCE:$PAYMENT_DEADLINE" in
            *[!0-9:]*|:*|*:)
                printf '{"success":false,"error":"numeric"}\n'
                return
                ;;
        esac

        NOW=$(date +%s)
        REMAINING=$((PAYMENT_DEADLINE - NOW))
        [ "$REMAINING" -lt 0 ] && REMAINING=0

        printf '{"success":true,"active":1,"balance":%s,"remaining":%s}\n' \
            "$PAYMENT_BALANCE" "$REMAINING"
        return
    fi
    # Respons khusus untuk polling AJAX
    if [ "$ajax" = "1" ] && [ "$action" = "status" ]; then
        PAYMENT_RESPONSE=$(
            /usr/bin/socket-test STATUS 2>/dev/null
        )

        PAYMENT_SUCCESS=$(
            printf '%s' "$PAYMENT_RESPONSE" |
            jsonfilter -e '@.success' 2>/dev/null
        )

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

        [ "$PAYMENT_SUCCESS" = "true" ] || {
            printf '{"success":false,"error":"payment_status"}\n'
            return
        }

        case "$PAYMENT_ACTIVE" in
            0|1) ;;
            *) printf '{"success":false,"error":"active"}\n'; return ;;
        esac

        case "$PAYMENT_BALANCE:$PAYMENT_DEADLINE" in
            *[!0-9:]*|:*|*:)
                printf '{"success":false,"error":"numeric"}\n'
                return
                ;;
        esac

        if [ "$PAYMENT_ACTIVE" = "1" ]; then
            PAYMENT_OWNER_IP=$(
                printf '%s' "$PAYMENT_RESPONSE" |
                jsonfilter -e '@.owner_ip' 2>/dev/null
            )

            PAYMENT_OWNER_MAC=$(
                printf '%s' "$PAYMENT_RESPONSE" |
                jsonfilter -e '@.owner_mac' 2>/dev/null
            )

            [ -n "$clientip" ] &&
            [ -n "$clientmac" ] &&
            [ "$PAYMENT_OWNER_IP" = "$clientip" ] &&
            [ "$(printf '%s' "$PAYMENT_OWNER_MAC" | tr 'A-F' 'a-f')" = "$(printf '%s' "$clientmac" | tr 'A-F' 'a-f')" ] || {
                printf '{"success":false,"error":"owner_mismatch"}\n'
                return
            }
        else
            PAYMENT_BALANCE=0
            PAYMENT_DEADLINE=0
        fi

        NOW=$(date +%s)
        REMAINING=$((PAYMENT_DEADLINE - NOW))
        [ "$REMAINING" -lt 0 ] && REMAINING=0

        printf '{"success":true,"active":%s,"balance":%s,"remaining":%s}\n' \
            "$PAYMENT_ACTIVE" "$PAYMENT_BALANCE" "$REMAINING"
        return
    fi
    # AJAX khusus untuk pembatalan sesi
    if [ "$ajax" = "1" ] && [ "$action" = "cancel" ]; then
        if [ -z "$clientip" ] || [ -z "$clientmac" ]; then
            printf '{"success":false,"error":"invalid_identity"}\n'
            return
        fi

        PAYMENT_RESPONSE=$(
            /usr/bin/socket-test CANCEL "$clientip" "$clientmac" 2>/dev/null
        )

        PAYMENT_SUCCESS=$(
            printf '%s' "$PAYMENT_RESPONSE" |
            jsonfilter -e '@.success' 2>/dev/null
        )

        PAYMENT_ERROR=$(
            printf '%s' "$PAYMENT_RESPONSE" |
            jsonfilter -e '@.error' 2>/dev/null
        )

        if [ "$PAYMENT_SUCCESS" = "true" ] ||
           [ "$PAYMENT_ERROR" = "no_active_session" ]; then
            printf '{"success":true,"action":"cancelled"}\n'
        else
            printf '{"success":false,"error":"cancel_failed"}\n'
        fi
        return
    fi
    # AJAX khusus untuk proses pembayaran
    if [ "$ajax" = "1" ] && [ "$action" = "pay" ]; then
        if payment_commit; then
            printf '{"success":true,"paid_amount":%s,"duration_minutes":%s}\n' \
                "$PAYMENT_PAID_AMOUNT" "$PAYMENT_DURATION_MINUTES"
        else
            printf '{"success":false,"error":"commit_failed"}\n'
        fi
        return
    fi

    # Pulihkan alur Continue jika portal dibuka ulang
    if [ -z "$continue" ] && [ -z "$action" ] && payment_status && [ "$PAYMENT_COMMITTED" = "1" ] && is_positive_integer "$PAYMENT_PAID_AMOUNT"; then
           PAYMENT_DURATION_MINUTES=$((PAYMENT_PAID_AMOUNT / 500 * 30))
        continue="clicked"
    fi

    if [ "$continue" = "clicked" ]; then
        if payment_status &&
           [ "$PAYMENT_COMMITTED" = "1" ] &&
           is_positive_integer "$PAYMENT_PAID_AMOUNT"; then
            PAYMENT_DURATION_MINUTES=$((PAYMENT_PAID_AMOUNT / 500 * 30))
            echo '<h2>Pembayaran Berhasil</h2>'
            echo "<p>Nominal pembayaran: Rp $PAYMENT_PAID_AMOUNT</p>"
            echo "<p>Durasi akses: $PAYMENT_DURATION_MINUTES menit</p>"
            echo '<p>Tekan Continue untuk mengaktifkan internet.</p>'
            echo '<form action="/opennds_preauth/" method="get">'
            echo "<input type=\"hidden\" name=\"fas\" value=\"$fas\">"
            echo '<input type="hidden" name="landing" value="yes">'
            echo '<input type="submit" value="Continue">'
            echo '</form>'
        else
            echo '<h2>Pembayaran belum terkonfirmasi.</h2>'
        fi
        page_footer
        return
    fi
    # Halaman pertama: belum membuat sesi
    if [ -z "$action" ]; then
        echo '<div id="startPanel">'
        echo '<h2>HOTSPOT KOIN</h2>'
        echo '<p>Tekan tombol untuk memulai sesi dan hitungan waktu 60 detik.</p>'
        echo '<form id="startForm" action="/opennds_preauth/" method="get">'
        echo "<input type=\"hidden\" name=\"fas\" value=\"$fas\">"
        echo '<input type="hidden" name="action" value="start">'
        echo '<input type="submit" value="Mulai Masukkan Koin">'
        echo '</form>'
        echo '<p id="startMessage"></p>'
        echo '</div>'

        NOW=$(date +%s)
        echo '<div id="sessionPanel" style="display:none">'
        echo '<h2>HOTSPOT KOIN</h2>'
        echo '<h3>Saldo: Rp <span id="saldo">0</span></h3>'
        echo "<p>Sisa waktu memasukkan koin: <span id=\"countdown\" data-deadline=\"0\" data-server-now=\"$NOW\">0</span> detik</p>"
        echo '<p id="ajaxMessage"></p>'
        echo '<form id="refreshForm" data-enabled="0" action="/opennds_preauth/" method="get">'
        echo "<input type=\"hidden\" name=\"fas\" value=\"$fas\">"
        echo '<input type="hidden" name="action" value="status">'
        echo '<input type="submit" value="Perbarui Saldo">'
        echo '</form>'
        echo "<form id=\"payForm\" action=\"/opennds_preauth/\" method=\"get\" style=\"display:none\">"
        echo "<input type=\"hidden\" name=\"fas\" value=\"$fas\">"
        echo '<input type="hidden" name="action" value="pay">'
        echo '<input type="submit" value="Bayar">'
        echo '</form>'
        echo '<button type="button" id="cancelButton">Batalkan</button>'
        echo '</div>'

        page_footer
        return
    fi
    case "$action" in
        start)
            if payment_start; then
                :
            elif [ "$PAYMENT_START_RESULT" = "busy" ]; then
                echo '<h2>HOTSPOT KOIN</h2>'
                echo '<h3>Sistem sedang sibuk</h3>'
                echo '<p>Pelanggan lain sedang menggunakan layanan pembayaran.</p>'
                echo '<p>Silakan coba lagi setelah transaksi selesai.</p>'
                echo '<form action="/opennds_preauth/" method="get">'
                echo "<input type=\"hidden\" name=\"fas\" value=\"$fas\">"
                echo '<input type="hidden" name="action" value="start">'
                echo '<input type="submit" value="Coba Lagi">'
                echo '</form>'
        page_footer
                return
            else
                PAYMENT_ERROR="Layanan pembayaran sementara tidak tersedia. Silakan coba lagi."
            fi
            ;;
        status)
            ;;
        pay)
            if payment_commit; then
                case "$PAYMENT_DURATION_MINUTES" in
                    ''|*[!0-9]*)
                        PAYMENT_ERROR="Durasi pembayaran tidak valid."
                        ;;
                    *)
                        if [ "$PAYMENT_DURATION_MINUTES" -le 0 ]; then
                            PAYMENT_ERROR="Durasi pembayaran tidak valid."
                        else
                            echo '<h2>Pembayaran Berhasil</h2>'
                            echo "<p>Nominal pembayaran: Rp $PAYMENT_PAID_AMOUNT</p>"
                            echo "<p>Durasi akses: $PAYMENT_DURATION_MINUTES menit</p>"
                            echo '<form action="/opennds_preauth/" method="get">'
                            echo "<input type=\"hidden\" name=\"fas\" value=\"$fas\">"
                            echo '<input type="hidden" name="continue" value="clicked">'
                            echo '<input type="submit" value="Continue">'
                            echo '</form>'
        page_footer
                            return
                        fi
                        ;;
                esac
            else
                PAYMENT_ERROR="Pembayaran gagal. Periksa saldo dan coba lagi."
            fi
            ;;
        *)
            PAYMENT_ERROR="Aksi portal tidak dikenal."
            ;;
    esac

    if [ -z "$PAYMENT_ERROR" ] && ! payment_status; then
        PAYMENT_ERROR="Sesi tidak ditemukan atau bukan milik perangkat ini."
    fi

    echo '<h2>HOTSPOT KOIN</h2>'

    if [ -n "$PAYMENT_ERROR" ]; then
        echo "<p>$PAYMENT_ERROR</p>"
        page_footer
        return
    fi

    # Validasi nilai dari paymentd sebelum operasi angka
    case "$PAYMENT_BALANCE" in
        ''|*[!0-9]*) PAYMENT_ERROR="Data saldo tidak valid." ;;
    esac

    case "$PAYMENT_DEADLINE" in
        ''|*[!0-9]*) PAYMENT_ERROR="Data batas waktu tidak valid." ;;
    esac

    case "$PAYMENT_ACTIVE" in
        0|1) ;;
        *) PAYMENT_ERROR="Status sesi tidak valid." ;;
    esac

    if [ -n "$PAYMENT_ERROR" ]; then
        echo "<p>$PAYMENT_ERROR</p>"
        page_footer
        return
    fi

    NOW=$(date +%s)
    REMAINING=$((PAYMENT_DEADLINE - NOW))
    [ "$REMAINING" -lt 0 ] && REMAINING=0

    echo '<h3>Saldo: Rp <span id="saldo">'"$PAYMENT_BALANCE"'</span></h3>'
    echo "<p>Sisa waktu memasukkan koin: <span id="countdown" data-deadline="$PAYMENT_DEADLINE" data-server-now="$NOW">$REMAINING</span> detik</p>"
    echo '<p id="ajaxMessage"></p>'

    echo '<form id="refreshForm" action="/opennds_preauth/" method="get">'
    echo "<input type=\"hidden\" name=\"fas\" value=\"$fas\">"
    echo '<input type="hidden" name="action" value="status">'
    echo '<input type="submit" value="Perbarui Saldo">'
    echo '</form>'

    # Tombol Bayar selalu tersedia, dikendalikan oleh JavaScript
    echo "<form id=\"payForm\" action=\"/opennds_preauth/\" method=\"get\" style=\"display:none\">"
    echo "<input type=\"hidden\" name=\"fas\" value=\"$fas\">"
    echo "<input type=\"hidden\" name=\"action\" value=\"pay\">"
    echo "<input type=\"submit\" value=\"Bayar\">"
    echo "</form>"
        echo '<button type="button" id="cancelButton">Batalkan Sesi</button>'


    page_footer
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
landing_page() {
    if ! payment_status; then
        echo '<h2>Autentikasi Ditolak</h2>'
        echo '<p>Sesi pembayaran tidak ditemukan atau bukan milik perangkat ini.</p>'
        exit 0
    fi

    if [ "$PAYMENT_COMMITTED" != "1" ]; then
        echo '<h2>Pembayaran Tidak Dapat Diproses</h2>'
        echo '<p>Status pembayaran bukan menunggu autentikasi.</p>'
        exit 0
    fi

    case "$PAYMENT_PAID_AMOUNT" in
        ''|*[!0-9]*)
            echo '<h2>Data Pembayaran Tidak Valid</h2>'
            exit 0
            ;;
    esac

    if [ "$PAYMENT_PAID_AMOUNT" -le 0 ] ||
       [ $((PAYMENT_PAID_AMOUNT % 500)) -ne 0 ]; then
        echo '<h2>Nominal Pembayaran Tidak Valid</h2>'
        exit 0
    fi

    session_length=$((PAYMENT_PAID_AMOUNT / 500 * 30))
    if [ "$session_length" -le 0 ]; then
        echo '<h2>Durasi Pembayaran Tidak Valid</h2>'
        exit 0
    fi

    quotas="$session_length $upload_rate $download_rate $upload_quota $download_quota"

    if [ ! -r "$mountpoint/ndscids/ndsinfo" ]; then
        echo '<h2>Informasi gateway tidak tersedia</h2>'
        exit 0
    fi
    auth_log

    if [ "$ndsstatus" = "authenticated" ]; then
        if payment_ack; then
            ACK_SUCCESS="true"
        else
            ACK_SUCCESS="false"
        fi
        echo '<h2>Internet Berhasil Diaktifkan</h2>'
        echo "<p>Durasi akses: $session_length menit</p>"
        if [ "$ACK_SUCCESS" != "true" ]; then
            echo '<p>Autentikasi berhasil. Konfirmasi pembayaran masih menunggu penyelesaian.</p>'
        fi
    else
        echo '<h2>Autentikasi Gagal</h2>'
        echo '<p>Pembayaran tetap tersimpan. Silakan coba kembali.</p>'
    fi

    exit 0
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
# Membaca status sesi pembayaran klien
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

# Melakukan COMMIT pembayaran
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

# Custom header HOTSPOT KOIN
header() {
        [ "$ajax" = "1" ] && return
        gatewayurl=$(printf "${gatewayurl//%/\\x}")
        echo "<!DOCTYPE html>
                <html>
                <head>
                <meta http-equiv=\"Cache-Control\" content=\"no-cache, no-store, must-revalidate\">
                <meta http-equiv=\"Pragma\" content=\"no-cache\">
                <meta http-equiv=\"Expires\" content=\"0\">
                <meta charset=\"utf-8\">
                <meta name=\"viewport\" content=\"width=device-width, initial-scale=1.0\">
                <link rel=\"shortcut icon\" href=\"$gatewayurl/images/splash.jpg\" type=\"image/x-icon\">
                <link rel=\"stylesheet\" type=\"text/css\" href=\"$gatewayurl/koin.css\">
                <script src="$gatewayurl/koin.js" defer></script>
                <title>$gatewayname</title>
                </head>
                <body>
                <div class=\"offset\">
                <med-blue>
                        $gatewayname <br>
                </med-blue>
                <div class=\"insert\" style=\"max-width:100%;\">
        "
}
