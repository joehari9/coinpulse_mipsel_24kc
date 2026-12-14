// AJAX START SESI KOIN
document.addEventListener("DOMContentLoaded", function () {
    var form = document.getElementById("startForm");
    if (!form) return;

    var fasInput = form.querySelector('input[name="fas"]');
    var button = form.querySelector('input[type="submit"]');
    var message = document.getElementById("startMessage");
    var startPanel = document.getElementById("startPanel");
    var sessionPanel = document.getElementById("sessionPanel");
    var saldo = document.getElementById("saldo");
    var payForm = document.getElementById("payForm");

    form.addEventListener("submit", function (event) {
        event.preventDefault();

        if (form.dataset.loading === "1") return;

        if (!fasInput || !fasInput.value) {
            if (message) message.textContent = "Data sesi tidak ditemukan.";
            return;
        }

        form.dataset.loading = "1";

        if (button) {
            button.disabled = true;
            button.value = "Memulai sesi...";
        }

        if (message) {
            message.innerHTML =
                '<span class="koin-spinner"></span> Menyiapkan sesi koin...';
        }

        var url = form.getAttribute("action") + "?fas=" +
            encodeURIComponent(fasInput.value + ", action=start, ajax=1");

        fetch(url, {
            method: "GET",
            credentials: "same-origin",
            cache: "no-store"
        })
        .then(function (response) {
            return response.text().then(function (text) {
                var data;

                try {
                    data = JSON.parse(text);
                } catch (error) {
                    throw new Error("Respons bukan JSON (HTTP " +
                        response.status + ")");
                }

                if (!response.ok) {
                    throw new Error("HTTP " + response.status);
                }

                return data;
            });
        })
        .then(function (data) {
            if (!data || data.success !== true) {
                if (data && data.error === "busy") {
                    throw new Error("Sistem sedang digunakan pelanggan lain.");
                }

                throw new Error(
                    data && data.error ? data.error : "Gagal memulai sesi."
                );
            }

            var balance = Number(data.balance);
            var active = Number(data.active);
            var remaining = Number(data.remaining);

            if (!Number.isFinite(balance) ||
                active !== 1 ||
                !Number.isFinite(remaining) ||
                remaining < 0) {
                throw new Error("Data sesi tidak valid.");
            }

            if (saldo) saldo.textContent = balance;

            if (payForm) {
                payForm.style.display =
                    balance > 0 ? "" : "none";
            }

            if (startPanel) startPanel.style.display = "none";
            if (sessionPanel) sessionPanel.style.display = "";

            if (typeof window.syncKoinCountdown === "function") {
                window.syncKoinCountdown(remaining);
            }

            if (typeof window.startKoinPolling === "function") {
                window.startKoinPolling();
            }
        })
        .catch(function (error) {
            if (message) {
                message.textContent = "Gagal memulai sesi: " + error.message;
            }
        })
        .finally(function () {
            form.dataset.loading = "0";

            if (button) {
                button.disabled = false;
                button.value = "Mulai Masukkan Koin";
            }
        });
    });
});

// COUNTDOWN BERBASIS DEADLINE SERVER
document.addEventListener("DOMContentLoaded", function () {
    var el = document.getElementById("countdown");
    if (!el) return;

    var deadline = Number(el.getAttribute("data-deadline"));
    var serverNow = Number(el.getAttribute("data-server-now"));
    var browserStart = Date.now();
    var countdownTimer = null;
    var autoCancelTriggered = false;
    window.koinPaymentInProgress = false;

    function updateCountdown() {
        var elapsed = Math.floor((Date.now() - browserStart) / 1000);
        var remaining = Math.max(0, deadline - serverNow - elapsed);
        el.textContent = remaining;
        if (remaining > 0) autoCancelTriggered = false;
        if (remaining === 0 && window.koinSessionActive &&
            !window.koinPaymentInProgress &&
            !autoCancelTriggered) {
            autoCancelTriggered = true;
            if (typeof window.cancelKoinSession === "function")
                window.cancelKoinSession();
        }
    }

    window.syncKoinCountdown = function (remaining) {
        if (remaining > 0) autoCancelTriggered = false;
        serverNow = Math.floor(Date.now() / 1000);
        deadline = serverNow + remaining;
        browserStart = Date.now();
        updateCountdown();
    };

    updateCountdown();
    countdownTimer = setInterval(updateCountdown, 1000);
    window.stopKoinCountdown = function () {
        if (countdownTimer !== null) {
            clearInterval(countdownTimer);
            countdownTimer = null;
        }
    };
});

// AJAX SALDO DAN POLLING OTOMATIS
document.addEventListener("DOMContentLoaded", function () {
    var form = document.getElementById("refreshForm");
    if (!form) return;

    var fasInput = form.querySelector('input[name="fas"]');
    var button = form.querySelector('input[type="submit"]');
    var saldo = document.getElementById("saldo");
    var message = document.getElementById("ajaxMessage");
    var payForm = document.getElementById("payForm");

    var inFlight = false;
    var refreshTimer = null;
    var ajaxState = window.koinAjaxState ||
        (window.koinAjaxState = { generation: 0, transaction: null });

    function updateStatus(manual) {
        if (inFlight || ajaxState.transaction) return;
        var requestGeneration = ajaxState.generation;

        if (!fasInput || !fasInput.value) {
            if (manual && message) {
                message.textContent = "Data sesi tidak ditemukan.";
            }
            return;
        }

        inFlight = true;

        if (manual && button) {
            button.disabled = true;
            button.value = "Memperbarui...";
        }

        var url = form.getAttribute("action") + "?fas=" +
            encodeURIComponent(fasInput.value + ", action=status, ajax=1");

        fetch(url, {
            method: "GET",
            credentials: "same-origin",
            cache: "no-store"
        })
        .then(function (response) {
            return response.text().then(function (text) {
                var data;

                try {
                    data = JSON.parse(text);
                } catch (error) {
                    throw new Error("Respons bukan JSON (HTTP " +
                        response.status + ")");
                }

                if (!response.ok) {
                    throw new Error("HTTP " + response.status);
                }

                return data;
            });
        })
        .then(function (data) {
            if (requestGeneration !== ajaxState.generation ||
                ajaxState.transaction ||
                window.koinPaymentInProgress) return;
            if (!data || data.success !== true) {
                throw new Error(
                    data && data.error ? data.error : "Status tidak valid"
                );
            }

            var balance = Number(data.balance);
            var active = Number(data.active);
            var remaining = Number(data.remaining);

            if (!Number.isFinite(balance) ||
                !Number.isFinite(active) ||
                !Number.isFinite(remaining)) {
                throw new Error("Data saldo tidak valid");
            }

            // Hapus notifikasi kegagalan polling lama setelah STATUS pulih.
            // Pesan sukses manual tetap ditangani di bawah.
            if (!manual && message) {
                message.textContent = "";
            }

            if (active === 0) {
                // STATUS memastikan sesi sudah tidak aktif (misalnya BATAL
                // berhasil di server tetapi respons AJAX terputus).
                window.koinSessionActive = false;
                if (typeof window.stopRefresh === "function") {
                    window.stopRefresh();
                }
                if (typeof window.stopKoinCountdown === "function") {
                    window.stopKoinCountdown();
                }

                if (saldo) saldo.textContent = "0";
                if (payForm) payForm.style.display = "none";

                var sessionPanel = document.getElementById("sessionPanel");
                var startPanel = document.getElementById("startPanel");
                if (sessionPanel) sessionPanel.style.display = "none";
                if (startPanel) startPanel.style.display = "";

                var startMessage = document.getElementById("startMessage");
                if (startMessage) {
                    startMessage.textContent =
                        "Sesi sudah tidak aktif. Anda dapat memulai sesi baru.";
                }
                if (manual && message) {
                    message.textContent = "Sesi sudah tidak aktif.";
                }
                return;
            }

            if (saldo) saldo.textContent = balance;

            if (payForm) {
                payForm.style.display =
                    balance > 0 ? "" : "none";
            }

            if (typeof window.syncKoinCountdown === "function") {
                window.syncKoinCountdown(remaining);
            }

            if (manual && message) {
                message.textContent = "Saldo berhasil diperbarui.";
            }
        })
        .catch(function (error) {
            if (requestGeneration === ajaxState.generation &&
                !ajaxState.transaction && message) {
                message.textContent = "Gagal AJAX: " + error.message;
            }
        })
        .finally(function () {
            inFlight = false;

            if (manual && button && !ajaxState.transaction) {
                button.disabled = false;
                button.value = "Perbarui Saldo";
            }
        });
    }

    form.addEventListener("submit", function (event) {
        event.preventDefault();
        updateStatus(true);
    });

    window.startKoinPolling = function () {
        window.koinSessionActive = true;
        if (refreshTimer !== null) return;

        form.setAttribute("data-enabled", "1");

        updateStatus(false);

        refreshTimer = setInterval(function () {
            updateStatus(false);
        }, 500);
    };

    window.stopRefresh = function () {
        if (refreshTimer !== null) {
            clearInterval(refreshTimer);
            refreshTimer = null;
        }
    };
});

// AJAX PEMBAYARAN
document.addEventListener("DOMContentLoaded", function () {
    var form = document.getElementById("payForm");
    if (!form) return;

    var fasInput = form.querySelector('input[name="fas"]');
    var button = form.querySelector('input[type="submit"]');
    var message = document.getElementById("ajaxMessage");
    var ajaxState = window.koinAjaxState ||
        (window.koinAjaxState = { generation: 0, transaction: null });

    form.addEventListener("submit", function (event) {
        event.preventDefault();

        if (form.dataset.loading === "1" || ajaxState.transaction) return;

        if (!fasInput || !fasInput.value) {
            if (message) message.textContent = "Data sesi tidak ditemukan.";
            return;
        }

        form.dataset.loading = "1";
        ajaxState.transaction = "pay";
        ajaxState.generation += 1;
        window.koinPaymentInProgress = true;
        if (typeof window.stopRefresh === "function") window.stopRefresh();
        if (button) {
            button.disabled = true;
            button.value = "Memproses pembayaran...";
        }

        if (message) {
            message.innerHTML = '<span class="koin-spinner"></span> Memproses pembayaran...';
        }

        var url = form.getAttribute("action") + "?fas=" +
            encodeURIComponent(fasInput.value + ", action=pay, ajax=1");

        fetch(url, {
            method: "GET",
            credentials: "same-origin",
            cache: "no-store"
        })
        .then(function (response) {
            return response.text().then(function (text) {
                var data;
                try {
                    data = JSON.parse(text);
                } catch (error) {
                    throw new Error("Respons bukan JSON (HTTP " + response.status + ")");
                }

                if (!response.ok) throw new Error("HTTP " + response.status);
                return data;
            });
        })
        .then(function (data) {
            if (!data || data.success !== true) {
                throw new Error(data && data.error ? data.error : "Pembayaran gagal.");
            }

            var amount = Number(data.paid_amount);
            var duration = Number(data.duration_minutes);

            if (!Number.isFinite(amount) || amount <= 0 ||
                !Number.isFinite(duration) || duration <= 0) {
                throw new Error("Data pembayaran tidak valid.");
            }

            window.stopRefresh();

            var continueForm = document.createElement("form");
            continueForm.method = "get";
            continueForm.action = "/opennds_preauth/";

            var fasField = document.createElement("input");
            fasField.type = "hidden";
            fasField.name = "fas";
            fasField.value = fasInput.value;
            continueForm.appendChild(fasField);

            var continueField = document.createElement("input");
            continueField.type = "hidden";
            continueField.name = "continue";
            continueField.value = "clicked";
            continueForm.appendChild(continueField);

            document.body.appendChild(continueForm);
            continueForm.submit();
        })
        .catch(function (error) {
            // Respons jaringan gagal tidak membuktikan server gagal memproses BAYAR.
            // Jangan kirim ulang BAYAR. Muat ulang ThemeSpec tanpa action/continue:
            // ThemeSpec akan memeriksa committed=1 dan memulihkan alur Continue.
            ajaxState.transaction = "pay-uncertain";
            window.koinPaymentInProgress = true;
            if (message) {
                message.textContent = "Hasil pembayaran belum dapat dipastikan: " +
                    error.message + ". Memeriksa konfirmasi pembayaran...";
            }

            var portalUrl = form.getAttribute("action");
            if (!portalUrl) {
                if (message) {
                    message.textContent +=
                        " Silakan buka kembali portal untuk memeriksa status pembayaran.";
                }
                return;
            }

            window.location.replace(portalUrl + "?fas=" +
                encodeURIComponent(fasInput.value));
        })
        .finally(function () {
            form.dataset.loading = "0";
            if (button && !window.koinPaymentInProgress) {
                button.disabled = false;
                button.value = "Bayar";
            }
        });
    });
});

// AJAX PEMBATALAN SESI KOIN
document.addEventListener("DOMContentLoaded", function () {
    var button = document.getElementById("cancelButton");
    var form = document.getElementById("refreshForm");
    if (!button || !form) return;

    var fasInput = form.querySelector('input[name="fas"]');
    var message = document.getElementById("ajaxMessage");
    var cancelInFlight = false;
    var ajaxState = window.koinAjaxState ||
        (window.koinAjaxState = { generation: 0, transaction: null });

    window.cancelKoinSession = function () {
        if (cancelInFlight || ajaxState.transaction) return;
        if (!fasInput || !fasInput.value) {
            if (message) message.textContent = "Data sesi tidak ditemukan.";
            return;
        }

        cancelInFlight = true;
        ajaxState.transaction = "cancel";
        ajaxState.generation += 1;
        button.disabled = true;
        button.textContent = "Sedang membatalkan ...";

        if (typeof window.stopRefresh === "function") {
            window.stopRefresh();
        }

        var url = form.getAttribute("action") + "?fas=" +
            encodeURIComponent(fasInput.value + ", action=cancel, ajax=1");

        fetch(url, {
            method: "GET",
            credentials: "same-origin",
            cache: "no-store"
        })
        .then(function (response) {
            return response.text().then(function (text) {
                var data;
                try {
                    data = JSON.parse(text);
                } catch (error) {
                    throw new Error("Respons bukan JSON.");
                }
                if (!response.ok) throw new Error("HTTP " + response.status);
                return data;
            });
        })
        .then(function (data) {
            if (!data || data.success !== true) {
                throw new Error(data && data.error ?
                    data.error : "Pembatalan gagal.");
            }

            ajaxState.transaction = null;
            window.koinSessionActive = false;

            var sessionPanel = document.getElementById("sessionPanel");
            var startPanel = document.getElementById("startPanel");
            var saldo = document.getElementById("saldo");
            var payForm = document.getElementById("payForm");
            var countdown = document.getElementById("countdown");

            if (saldo) saldo.textContent = "0";
            if (payForm) payForm.style.display = "none";
            if (countdown) countdown.textContent = "0";

            if (sessionPanel && startPanel) {
                sessionPanel.style.display = "none";
                startPanel.style.display = "";
                var startMessage = document.getElementById("startMessage");
                if (startMessage) startMessage.textContent = "Sesi dibatalkan.";
            } else {
                window.location.href = form.getAttribute("action") +
                    "?fas=" + encodeURIComponent(fasInput.value);
            }
        })
        .catch(function (error) {
            // Status pembatalan tidak pasti bila respons jaringan terputus.
            // Jangan mengirim BATAL ulang; periksa kondisi sesi melalui STATUS.
            ajaxState.transaction = null;
            if (message) {
                message.textContent = "Hasil pembatalan belum dapat dipastikan: " +
                    error.message + ". Memeriksa status sesi...";
            }
            if (typeof window.startKoinPolling === "function") {
                window.startKoinPolling();
            }
        })
        .finally(function () {
            cancelInFlight = false;
            button.disabled = false;
            button.textContent = "Batalkan";
        });
    };

    button.addEventListener("click", function () {
        window.cancelKoinSession();
    });
});
