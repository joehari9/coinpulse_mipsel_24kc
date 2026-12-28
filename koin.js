/* WiFi Hotspot Koin - AJAX + SSE
 * SSE hanya memberi notifikasi perubahan. Saldo/status tetap dibaca dari AJAX STATUS.
 */
(function () {
    "use strict";

    function byId(id) {
        return document.getElementById(id);
    }

    function requestAction(action) {
        var form = byId("refreshForm");
        if (!form) return Promise.reject(new Error("Form status tidak tersedia."));
        var fas = form.querySelector('input[name="fas"]');
        if (!fas || !fas.value) return Promise.reject(new Error("Data FAS tidak tersedia."));

        var url = form.getAttribute("action") + "?fas=" +
            encodeURIComponent(fas.value + ", action=" + action + ", ajax=1");

        return fetch(url, {
            method: "GET",
            credentials: "same-origin",
            cache: "no-store"
        }).then(function (response) {
            return response.text().then(function (body) {
                var data;
                try {
                    data = JSON.parse(body);
                } catch (error) {
                    throw new Error("Respons server tidak valid (HTTP " + response.status + ").");
                }
                if (!response.ok) throw new Error("HTTP " + response.status);
                return data;
            });
        });
    }

    var eventSource = null;
    var statusBusy = false;
    var statusPending = false;
    var countdownTimer = null;
    var deadline = 0;
    var serverNow = 0;
    var browserStart = 0;
    var cancelBusy = false;
    var connectBusy = false;
    window.koinPaymentInProgress = false;
    window.koinSessionActive = false;

    function showMessage(id, text) {
        var node = byId(id);
        if (node) node.textContent = text || "";
    }

    function stopCountdown() {
        if (countdownTimer !== null) {
            window.clearInterval(countdownTimer);
            countdownTimer = null;
        }
    }

    function updateCountdown() {
        var node = byId("countdown");
        if (!node) {
            stopCountdown();
            return;
        }
        var elapsed = Math.floor((Date.now() - browserStart) / 1000);
        var remaining = Math.max(0, deadline - serverNow - elapsed);
        node.textContent = String(remaining);

        if (remaining === 0 && window.koinSessionActive &&
            !window.koinPaymentInProgress && !cancelBusy) {
            cancelSession();
        }
    }

    function syncCountdown(remaining) {
        var node = byId("countdown");
        if (!node) return;
        remaining = Math.max(0, Number(remaining) || 0);
        serverNow = Math.floor(Date.now() / 1000);
        deadline = serverNow + remaining;
        browserStart = Date.now();
        updateCountdown();
        if (countdownTimer === null) {
            countdownTimer = window.setInterval(updateCountdown, 1000);
        }
    }

    function renderStatus(data) {
        var active = Number(data.active);
        var balance = Number(data.balance);
        var committed = Number(data.committed);
        var paidAmount = Number(data.paid_amount);
        var remaining = Number(data.remaining);

        if (![active, balance, committed, paidAmount, remaining].every(Number.isFinite) ||
            (active !== 0 && active !== 1) ||
            (committed !== 0 && committed !== 1 && committed !== 2) ||
            balance < 0 || paidAmount < 0 || remaining < 0) {
            throw new Error("Data status pembayaran tidak valid.");
        }

        var startPanel = byId("startPanel");
        var sessionPanel = byId("sessionPanel");
        var saldo = byId("saldo");
        var connectButton = byId("connectButton");
        var cancelButton = byId("cancelButton");
        var countdown = byId("countdown");
        var sessionInfo = byId("sessionInfo");

        if (active === 1 && committed === 0) {
            window.koinSessionActive = true;
            if (startPanel) startPanel.style.display = "none";
            if (sessionPanel) sessionPanel.style.display = "";
            if (saldo) saldo.textContent = String(balance);
            if (connectButton) connectButton.style.display = balance > 0 ? "" : "none";
            if (cancelButton) cancelButton.style.display = "";
            // Baris countdown sengaja tetap tersembunyi; timer otomatis tetap berjalan.
            if (sessionInfo) sessionInfo.style.display = "none";
            syncCountdown(remaining);
            return;
        }

        if (active === 0 && committed === 1) {
            window.koinSessionActive = false;
            stopCountdown();
            if (startPanel) startPanel.style.display = "none";
            if (sessionPanel) sessionPanel.style.display = "";
            if (saldo) saldo.textContent = String(paidAmount);
            if (connectButton) connectButton.style.display = "";
            if (cancelButton) cancelButton.style.display = "none";
            if (countdown && countdown.parentNode) countdown.parentNode.style.display = "none";
            if (sessionInfo) {
                sessionInfo.style.display = "";
                sessionInfo.textContent = "Pembayaran tersimpan. Tekan HUBUNGKAN INTERNET untuk melanjutkan.";
            }
            return;
        }

        // committed=2 berarti autentikasi sudah pernah dikonfirmasi.
        // Jika klien kembali ke portal setelah akses berakhir, sesi koin baru boleh dimulai.
        if (active === 0 && committed === 2) {
            window.koinSessionActive = false;
            stopCountdown();
            stopEvents();
            if (sessionPanel) sessionPanel.style.display = "none";
            if (startPanel) startPanel.style.display = "";
            if (saldo) saldo.textContent = "0";
            if (connectButton) connectButton.style.display = "none";
            if (cancelButton) cancelButton.style.display = "none";
            return;
        }

        // Tidak ada sesi aktif/commit untuk klien ini.
        window.koinSessionActive = false;
        stopCountdown();
        stopEvents();
        if (sessionPanel) sessionPanel.style.display = "none";
        if (startPanel) startPanel.style.display = "";
        if (saldo) saldo.textContent = "0";
        if (connectButton) connectButton.style.display = "none";
        if (cancelButton) cancelButton.style.display = "none";
        if (countdown) countdown.textContent = "0";
    }

    function updateStatus() {
        if (statusBusy || window.koinPaymentInProgress) {
            statusPending = true;
            return;
        }
        statusBusy = true;
        requestAction("status")
            .then(function (data) {
                if (!data || data.success !== true) {
                    if (data && data.error === "owner_mismatch") {
                        renderStatus({
                            active: 0, balance: 0, remaining: 0,
                            committed: 0, paid_amount: 0
                        });
                        return;
                    }
                    throw new Error(data && data.error ? data.error : "Status tidak tersedia.");
                }
                renderStatus(data);
            })
            .catch(function (error) {
                showMessage("ajaxMessage", "Gagal membaca status: " + error.message);
            })
            .finally(function () {
                statusBusy = false;
                if (statusPending && !window.koinPaymentInProgress) {
                    statusPending = false;
                    updateStatus();
                }
            });
    }

    function startEvents() {
        if (eventSource || typeof window.EventSource === "undefined") return;
        eventSource = new EventSource(
            "http://10.10.10.1:8080/events"
        );
        eventSource.addEventListener("status", function () {
            if (window.koinPaymentInProgress) return;
            if (statusBusy) statusPending = true;
            else updateStatus();
        });
    }

    function stopEvents() {
        if (!eventSource) return;
        eventSource.close();
        eventSource = null;
    }

    function startStatusUpdates() {
        window.koinSessionActive = true;
        updateStatus();
        startEvents();
    }

    function startSession(event) {
        event.preventDefault();
        var form = byId("startForm");
        var button = form && form.querySelector('button[type="submit"]');
        if (!form || form.dataset.loading === "1") return;
        form.dataset.loading = "1";
        if (button) {
            button.disabled = true;
            button.textContent = "Menyiapkan sesi...";
        }
        showMessage("startMessage", "Menyiapkan sesi koin...");

        requestAction("start")
            .then(function (data) {
                if (!data || data.success !== true) {
                    var message = data && data.error === "busy" ?
                        "Sistem sedang digunakan pelanggan lain." :
                        (data && data.error ? data.error : "Gagal memulai sesi.");
                    throw new Error(message);
                }
                renderStatus(data);
                showMessage("startMessage", "");
                startEvents();
            })
            .catch(function (error) {
                showMessage("startMessage", "Gagal memulai sesi: " + error.message);
            })
            .finally(function () {
                form.dataset.loading = "0";
                if (button) {
                    button.disabled = false;
                    button.textContent = "MASUKKAN KOIN";
                }
            });
    }

    function connectInternet(event) {
        event.preventDefault();
        var form = byId("connectForm");
        var button = byId("connectButton");
        if (!form || connectBusy) return;

        connectBusy = true;
        window.koinPaymentInProgress = true;
        stopEvents();

        if (button) {
            button.disabled = true;
            button.textContent = "Memproses pembayaran...";
        }
        showMessage("ajaxMessage", "Memeriksa dan mengunci saldo koin...");

        requestAction("pay")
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

                showMessage("ajaxMessage", "Pembayaran tersimpan. Melanjutkan autentikasi...");
                // Kirim form asli tema baru. submit() native melewati handler ini.
                form.submit();
            })
            .catch(function (error) {
                window.koinPaymentInProgress = false;
                connectBusy = false;
                if (button) {
                    button.disabled = false;
                    button.textContent = "HUBUNGKAN INTERNET";
                }
                showMessage("ajaxMessage", "Gagal memproses pembayaran: " + error.message);
                startEvents();
                updateStatus();
            });
    }

    function cancelSession() {
        if (cancelBusy || window.koinPaymentInProgress) return;
        cancelBusy = true;
        stopEvents();
        var button = byId("cancelButton");
        if (button) {
            button.disabled = true;
            button.textContent = "Membatalkan...";
        }

        requestAction("cancel")
            .then(function (data) {
                if (!data || data.success !== true) {
                    throw new Error(data && data.error ? data.error : "Pembatalan gagal.");
                }
                window.koinSessionActive = false;
                stopCountdown();
                var sessionPanel = byId("sessionPanel");
                var startPanel = byId("startPanel");
                if (sessionPanel) sessionPanel.style.display = "none";
                if (startPanel) startPanel.style.display = "";
                var saldo = byId("saldo");
                var countdown = byId("countdown");
                var connectButton = byId("connectButton");
                if (saldo) saldo.textContent = "0";
                if (countdown) countdown.textContent = "0";
                if (connectButton) connectButton.style.display = "none";
                showMessage("startMessage", "Sesi dibatalkan.");
                showMessage("ajaxMessage", "");
            })
            .catch(function (error) {
                showMessage("ajaxMessage", "Gagal membatalkan sesi: " + error.message);
                startEvents();
                updateStatus();
            })
            .finally(function () {
                cancelBusy = false;
                if (button) {
                    button.disabled = false;
                    button.textContent = "BATAL";
                }
            });
    }

    document.addEventListener("DOMContentLoaded", function () {
        var startForm = byId("startForm");
        var connectForm = byId("connectForm");
        var cancelButton = byId("cancelButton");

        if (startForm) startForm.addEventListener("submit", startSession);
        if (connectForm) connectForm.addEventListener("submit", connectInternet);
        if (cancelButton) cancelButton.addEventListener("click", cancelSession);

        // Tutup koneksi saat dokumen ditinggalkan, termasuk ketika masuk BFCache.
        window.addEventListener("pagehide", function () {
            stopEvents();
        });
        // Saat halaman dipulihkan dari BFCache, buat koneksi baru dan sinkronkan status.
        window.addEventListener("pageshow", function (event) {
            if (event.persisted && window.koinSessionActive &&
                !window.koinPaymentInProgress) {
                startEvents();
                updateStatus();
            }
        });

        var sessionPanel = byId("sessionPanel");
        if (sessionPanel && sessionPanel.style.display !== "none") {
            startStatusUpdates();
        }
    });
})();
