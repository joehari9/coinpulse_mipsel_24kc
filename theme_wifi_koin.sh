#!/bin/sh

. /usr/lib/opennds/theme_click-to-continue-basic.sh

title="WiFi Hotspot Minimal"

generate_splash_sequence() {
    if [ "$continue" = "clicked" ]; then
        landing_page
        return
    fi

    echo '<!DOCTYPE html>
<html lang="id">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta http-equiv="Cache-Control" content="no-cache, no-store, must-revalidate">
<title>WiFi Hotspot</title>
<link rel="stylesheet" type="text/css" href="'"$gatewayurl"'/login.css">
</head>
<body>
<div class="container">
<h2>WiFi Hotspot</h2>
<p>Selamat datang!<br>Tekan tombol di bawah untuk masuk internet.</p>
<form action="/opennds_preauth/" method="get">
<input type="hidden" name="fas" value="'"$fas"'">
<input type="hidden" name="continue" value="clicked">
<input type="hidden" name="landing" value="yes">
<button type="submit">MASUK INTERNET</button>
</form>
<div class="footer">Hotspot Koin Mini</div>
</div>
</body>
</html>'
}

ndscustomparams=""
ndscustomimages=""
ndscustomfiles=""
fasvarlist="$fasvarlist"
additionalthemevars=""
ndsparamlist="$ndsparamlist"
userinfo="$title"


# Loader bersama untuk pengalihan ke halaman status.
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

# Pengalihan setelah autentikasi berhasil.
landing_page() {
    originurl=$(printf "${originurl//%/\\x}")
    gatewayurl=$(printf "${gatewayurl//%/\\x}")

    configure_log_location
    . "$mountpoint/ndscids/ndsinfo"

    if [ "$continue" != "clicked" ]; then
        continue_form
        footer
        return
    fi

    auth_log

    if [ "$ndsstatus" = "authenticated" ]; then
        show_redirect_loader
        exit 0
    else
        show_redirect_loader "Login gagal" "Kembali ke halaman login..."
        exit 0
    fi

    read_terms
    footer
}

# Pengalihan jika klien sudah terautentikasi.
check_authenticated() {
    if [ "$status" = "authenticated" ]; then
        show_redirect_loader
        exit 0
    fi
}
