#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <errno.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/time.h>
#include <arpa/inet.h>
#include <time.h>
#include <limits.h>
#include <sys/types.h>
#include <strings.h>

#define SOCKET_FILE "/tmp/payment-control.sock"
#define SOCKET_BUFFER 512
#define BAD_FILE "/tmp/coin-events.bad"
#define EVENT_FILE   "/tmp/coin-events.log"
#define PENDING_FILE "/tmp/coin-events.pending"
#define LOCK_FILE    "/tmp/coin-events.lock"
#define STATE_FILE   "/tmp/payment-session.json"
#define STATE_LOCK_FILE "/tmp/payment-state.lock"

#define BUFFER_SIZE 512
#define CONFIG_FILE "/etc/coinpulse/koin.conf"
#define MAX_DURATION 86400
#define TX_LOW_START   "/root/tx_low >/dev/null 2>&1 &"
#define TX_LOW_RESTART "/root/tx_low --restart >/dev/null 2>&1"
#define TX_LOW_STOP    "/root/tx_low --stop >/dev/null 2>&1"

typedef struct {
    int active;
    long long balance;
    unsigned long long last_event_id;
    long long started_at;
    long long expires_at;
    long long coin_deadline;
    char owner_ip[16];
    char owner_mac[18];

    int committed;
    long long paid_amount;
    long long committed_at;
} PaymentState;

/* Function prototypes */


static int write_all(int fd, const char *data, size_t len);

static int save_state(const PaymentState *s);
static int load_state(PaymentState *s);

static int parse_event(
    const char *line,
    unsigned long long *id,
    long long *timestamp,
    long long *nominal,
    int *pulses
);

static int rotate_queue_locked(void);
static int rotate_queue(void);
static int flush_event_queue(void);

static int lock_payment_state(void);
static void unlock_payment_state(int fd);
static int process_pending(void);

static void handle_commit(
    const char *ip,
    const char *mac,
    char *response,
    size_t response_size
);

static void handle_ack(
    const char *ip,
    const char *mac,
    char *response,
    size_t response_size
);

static void handle_cancel(
    const char *ip,
    const char *mac,
    char *response,
    size_t response_size
);

static int valid_mac(const char *mac);

static void handle_start(
    const char *ip,
    const char *mac,
    char *response,
    size_t response_size
)
{
    struct in_addr addr;
    int event_lockfd = -1;
    int state_lockfd = -1;
    int resumed = 0;
    int result = -1;
    PaymentState state;

    if (inet_pton(AF_INET, ip, &addr) != 1 ||
        !valid_mac(mac)) {
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"invalid_identity\"}\n");
        return;
    }

    /*
     * Semua perubahan lifecycle memakai urutan lock yang sama:
     * event queue -> payment state. Event queue tetap dikunci
     * sampai TX_LOW mencapai READY atau proses gagal.
     */
    event_lockfd = open(LOCK_FILE, O_CREAT | O_RDWR, 0600);
    if (event_lockfd < 0) {
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"event_lock_open_failed\"}\n");
        goto out;
    }

    while (flock(event_lockfd, LOCK_EX) < 0) {
        if (errno == EINTR)
            continue;
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"event_lock_failed\"}\n");
        goto out;
    }

    /* Pastikan seluruh event terdahulu diproses sebelum START. */
    if (flush_event_queue() < 0) {
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"event_flush_failed\"}\n");
        goto out;
    }

    state_lockfd = lock_payment_state();
    if (state_lockfd < 0) {
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"state_lock_failed\"}\n");
        goto out;
    }

    if (load_state(&state) < 0) {
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"state_read_failed\"}\n");
        goto out;
    }

    long long now = (long long)time(NULL);
    if (now <= 0) {
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"clock_error\"}\n");
        goto out;
    }

    /*
     * COMMIT sudah dilakukan, tetapi autentikasi openNDS
     * belum dikonfirmasi.
     */
    if (state.committed == 1) {
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"commit_pending\"}\n");
        goto out;
    }

    if (state.active) {
        if (strcmp(state.owner_ip, ip) != 0 ||
            strcasecmp(state.owner_mac, mac) != 0) {
            snprintf(response, response_size,
                     "{\"success\":false,"
                     "\"error\":\"session_busy\"}\n");
            goto out;
        }

        /* Jendela pemasukan koin sudah habis. */
        if (now >= state.coin_deadline) {
            snprintf(response, response_size,
                     "{\"success\":false,"
                     "\"error\":\"coin_window_expired\"}\n");
            goto out;
        }

        resumed = 1;
    } else {
        /*
         * Membuat sesi baru.
         * last_event_id sengaja tidak direset.
         */
        state.active = 1;
        state.balance = 0;
        state.started_at = now;
        state.expires_at = 0;
        state.coin_deadline = 0;

        state.committed = 0;
        state.paid_amount = 0;
        state.committed_at = 0;

        snprintf(state.owner_ip, sizeof(state.owner_ip), "%s", ip);
        snprintf(state.owner_mac, sizeof(state.owner_mac), "%s", mac);
    }

    if (now > LLONG_MAX - coin_window_duration) {
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"clock_overflow\"}\n");
        goto out;
    }

    state.coin_deadline = now + coin_window_duration;

    if (save_state(&state) < 0) {
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"state_save_failed\"}\n");
        goto out;
    }

    unlock_payment_state(state_lockfd);
    state_lockfd = -1;

    /*
     * Event lock masih dipegang agar CANCEL/expiry/COMMIT dan
     * pemrosesan event tidak dapat menyela start/recovery TX_LOW.
     */
    if (resumed) {
        if (tx_low_restart_or_recover() < 0) {
            tx_low_control(TX_LOW_STOP);
            snprintf(response, response_size,
                     "{\"success\":false,"
                     "\"error\":\"tx_low_not_ready\"}\n");
            goto out;
        }
    } else {
        if (tx_low_control(TX_LOW_START) < 0) {
            tx_low_control(TX_LOW_STOP);
            snprintf(response, response_size,
                     "{\"success\":false,"
                     "\"error\":\"tx_low_not_ready\"}\n");
            goto out;
        }
    }

    if (tx_low_wait_ready() < 0) {
        tx_low_control(TX_LOW_STOP);
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"tx_low_not_ready\"}\n");
        goto out;
    }

    snprintf(response, response_size,
             "{\"success\":true,"
             "\"action\":\"%s\","
             "\"active\":%d,"
             "\"balance\":%lld,"
             "\"coin_deadline\":%lld}\n",
             resumed ? "resumed" : "started",
             state.active,
             state.balance,
             state.coin_deadline);
    result = 0;

out:
    if (state_lockfd >= 0)
        unlock_payment_state(state_lockfd);
    if (event_lockfd >= 0) {
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
    }
    (void)result;
}



static void serve_socket_once(int server_fd)
{
    int client = accept(server_fd, NULL, NULL);

    if (client < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK &&
            errno != EINTR)
            perror("Socket accept");
        return;
    }

    struct timeval timeout = {
        .tv_sec = 1,
        .tv_usec = 0
    };

    if (setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                   &timeout, sizeof(timeout)) < 0) {
        perror("Mengatur socket timeout");
        close(client);
        return;
    }
    char request[SOCKET_BUFFER];
    char response[SOCKET_BUFFER];

    size_t pos = 0;
    int complete = 0;

    while (pos < sizeof(request) - 1) {
        ssize_t n = read(
            client,
            request + pos,
            sizeof(request) - 1 - pos
        );

        if (n < 0) {
            if (errno == EINTR)
                continue;

            break;
        }

        if (n == 0)
            break;

        for (ssize_t i = 0; i < n; i++) {
            if (request[pos + i] == '\0') {
                close(client);
                return;
            }
            if (request[pos + i] == '\n' ||
                request[pos + i] == '\r') {
                pos += (size_t)i;
                complete = 1;
                goto request_received;
            }
        }

        pos += (size_t)n;
    }

request_received:

    request[pos] = '\0';

    if (!complete) {
        close(client);
        return;
    }
    if (strcmp(request, "PING") == 0) {

        snprintf(response, sizeof(response),
                 "{\"success\":true,"
                 "\"service\":\"paymentd\","
                 "\"stage\":\"B1\"}\n");

    } else if (strcmp(request, "STATUS") == 0) {

        int lockfd = lock_payment_state();

        if (lockfd < 0) {
            snprintf(response, sizeof(response),
                     "{\"success\":false,"
                     "\"error\":\"state_lock_failed\"}\n");
        } else {
            PaymentState state;

            if (load_state(&state) == 0) {
                snprintf(response, sizeof(response),
                "{\"success\":true,"
                "\"active\":%d,"
                "\"balance\":%lld,"
                "\"last_event_id\":%llu,"
                "\"started_at\":%lld,"
                "\"expires_at\":%lld,"
                "\"coin_deadline\":%lld,"
                "\"owner_ip\":\"%s\","
                "\"owner_mac\":\"%s\","
                "\"committed\":%d,"
                "\"paid_amount\":%lld,"
                "\"committed_at\":%lld}\n",
                state.active,
                state.balance,
                state.last_event_id,
                state.started_at,
                state.expires_at,
                state.coin_deadline,
                state.owner_ip,
                state.owner_mac,
                state.committed,
                state.paid_amount,
                state.committed_at);
            } else {
                snprintf(response, sizeof(response),
                    "{\"success\":false,"
                    "\"error\":\"state_read_failed\"}\n");
            }

            unlock_payment_state(lockfd);
        }

    
    } else if (strncmp(request, "START ", 6) == 0) {

        char ip[16];
        char mac[18];
        char extra;

        int count = sscanf(
            request + 6,
            "%15s %17s %c",
            ip,
            mac,
            &extra
        );

        if (count != 2) {
            snprintf(response, sizeof(response),
                     "{\"success\":false,"
                     "\"error\":\"invalid_request\"}\n");
        
        } else {
            handle_start(
                ip,
                mac,
                response,
                sizeof(response)
            );
        }

    } else if (strncmp(request, "COMMIT ", 7) == 0) {

        char ip[16];
        char mac[18];
        char extra;

        int count = sscanf(
            request + 7,
            "%15s %17s %c",
            ip,
            mac,
            &extra
        );

        if (count != 2) {
            snprintf(response, sizeof(response),
                     "{\"success\":false,"
                     "\"error\":\"invalid_request\"}\n");
        } else {
            handle_commit(
                ip,
                mac,
                response,
                sizeof(response)
            );
        }

    
    } else if (strncmp(request, "ACK ", 4) == 0) {

        char ip[16];
        char mac[18];
        char extra;

        int count = sscanf(
            request + 4,
            "%15s %17s %c",
            ip,
            mac,
            &extra
        );

        if (count != 2) {
            snprintf(response, sizeof(response),
                     "{\"success\":false,"
                     "\"error\":\"invalid_request\"}\n");
        } else {
            handle_ack(
                ip,
                mac,
                response,
                sizeof(response)
            );
        }

    } else if (strncmp(request, "CANCEL ", 7) == 0) {

        char ip[16];
        char mac[18];
        char extra;

        int count = sscanf(
            request + 7,
            "%15s %17s %c",
            ip,
            mac,
            &extra
        );

        if (count != 2) {
            snprintf(response, sizeof(response),
                     "{\"success\":false,"
                     "\"error\":\"invalid_request\"}\n");
        } else {
            handle_cancel(
                ip,
                mac,
                response,
                sizeof(response)
            );
        }

    } else {

        snprintf(response, sizeof(response),
                 "{\"success\":false,"
                 "\"error\":\"unknown_command\"}\n");
    }

    if (write_all(client, response, strlen(response)) < 0) {
    fprintf(stderr, "Gagal mengirim respons socket: %s\n",
            strerror(errno));
}

close(client);
        
}



/*
 * LOCK_FILE harus sudah dikunci oleh pemanggil.
 */
static int flush_event_queue(void)
{
    /*
     * Proses pending lama terlebih dahulu.
     */
    if (access(PENDING_FILE, F_OK) == 0) {
        if (process_pending() < 0) {
            fprintf(stderr,
                    "Gagal memproses pending lama!\n");
            return -1;
        }
    }

    /*
     * Pindahkan event baru menjadi pending.
     * Pemanggil masih memegang LOCK_FILE.
     */
    int rotated = rotate_queue_locked();

    if (rotated < 0) {
        fprintf(stderr,
                "Gagal merotasi event queue!\n");
        return -1;
    }

    /*
     * Proses event yang baru dipindahkan.
     */
    if (rotated > 0) {
        if (process_pending() < 0) {
            fprintf(stderr,
                    "Gagal memproses pending baru!\n");
            return -1;
        }
    }

    return 0;
}



static int expire_payment_session(void)
{
    int event_lockfd = open(LOCK_FILE, O_CREAT | O_RDWR, 0600);
    if (event_lockfd < 0) {
        fprintf(stderr, "Expiry: gagal membuka event lock.\n");
        return -1;
    }

    while (flock(event_lockfd, LOCK_EX) < 0) {
        if (errno == EINTR)
            continue;
        fprintf(stderr, "Expiry: gagal mengunci event queue.\n");
        close(event_lockfd);
        return -1;
    }

    if (flush_event_queue() < 0) {
        fprintf(stderr,
                "Expiry: event flush gagal, sesi dipertahankan.\n");
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return -1;
    }

    int state_lockfd = lock_payment_state();
    if (state_lockfd < 0) {
        fprintf(stderr, "Expiry: gagal mengunci payment state.\n");
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return -1;
    }

    PaymentState state;
    if (load_state(&state) < 0) {
        fprintf(stderr, "Expiry: gagal membaca payment state.\n");
        unlock_payment_state(state_lockfd);
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return -1;
    }

    long long now = (long long)time(NULL);
    if (now <= 0) {
        fprintf(stderr, "Expiry: waktu sistem tidak valid.\n");
        unlock_payment_state(state_lockfd);
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return -1;
    }

    if (state.active != 1 || state.committed != 0 ||
        state.coin_deadline <= 0 || now < state.coin_deadline) {
        unlock_payment_state(state_lockfd);
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return 0;
    }

    /* Bebaskan state lock agar statusd tetap dapat membaca saat STOP. */
    unlock_payment_state(state_lockfd);

    if (tx_low_control(TX_LOW_STOP) < 0) {
        fprintf(stderr,
                "Expiry: TX_LOW gagal dihentikan; sesi dipertahankan.\n");
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return -1;
    }

    state_lockfd = lock_payment_state();
    if (state_lockfd < 0) {
        fprintf(stderr,
                "Expiry: STOP berhasil tetapi state lock ulang gagal; "
                "expiry akan dicoba lagi.\n");
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return -1;
    }

    if (load_state(&state) < 0) {
        fprintf(stderr,
                "Expiry: STOP berhasil tetapi state tidak dapat dibaca; "
                "expiry akan dicoba lagi.\n");
        unlock_payment_state(state_lockfd);
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return -1;
    }

    now = (long long)time(NULL);
    if (now <= 0) {
        fprintf(stderr,
                "Expiry: waktu sistem tidak valid setelah STOP.\n");
        unlock_payment_state(state_lockfd);
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return -1;
    }

    if (state.active == 1 && state.committed == 0 &&
        state.coin_deadline > 0 && now >= state.coin_deadline) {
        state.active = 0;
        state.balance = 0;
        state.started_at = 0;
        state.expires_at = 0;
        state.coin_deadline = 0;
        snprintf(state.owner_ip, sizeof(state.owner_ip), "-");
        snprintf(state.owner_mac, sizeof(state.owner_mac), "-");
        state.committed = 0;
        state.paid_amount = 0;
        state.committed_at = 0;

        /* last_event_id sengaja dipertahankan. */
        if (save_state(&state) < 0) {
            fprintf(stderr,
                    "Expiry: STOP berhasil tetapi penyimpanan state gagal; "
                    "expiry akan dicoba lagi.\n");
            unlock_payment_state(state_lockfd);
            flock(event_lockfd, LOCK_UN);
            close(event_lockfd);
            return -1;
        }

        printf("Expiry: sesi kedaluwarsa dilepas; "
               "last_event_id=%llu dipertahankan.\n",
               state.last_event_id);
        fflush(stdout);
    }

    unlock_payment_state(state_lockfd);
    flock(event_lockfd, LOCK_UN);
    close(event_lockfd);
    return 0;
}

static int recover_tx_low(void)
{
    PaymentState state;
    long long now;
    long long remaining;
    int lockfd;
    char command[128];

    /* Pastikan worker lama berhenti terlebih dahulu. */
    if (tx_low_control(TX_LOW_STOP) < 0) {
        fprintf(stderr, "Recovery: TX_LOW gagal dihentikan.\n");
        return -1;
    }

    /* Proses antrean dan expiry sebelum membaca state. */
    if (expire_payment_session() < 0) {
        fprintf(stderr,
                "Recovery: pemeriksaan expiry gagal; TX_LOW tetap berhenti.\n");
        return -1;
    }
    /* flush_event_queue dapat menghidupkan TX_LOW kembali. */
    if (tx_low_control(TX_LOW_STOP) < 0) {
        fprintf(stderr,
                "Recovery: TX_LOW gagal dihentikan setelah flush.\n");
        return -1;
    }


    lockfd = lock_payment_state();
    if (lockfd < 0) {
        fprintf(stderr, "Recovery: gagal mengunci payment state.\n");
        return -1;
    }

    if (load_state(&state) < 0) {
        fprintf(stderr, "Recovery: gagal membaca payment state.\n");
        unlock_payment_state(lockfd);
        return -1;
    }

    unlock_payment_state(lockfd);

    if (state.active != 1 || state.committed != 0) {
        printf("Recovery: tidak ada sesi koin aktif; TX_LOW tetap berhenti.\n");
        return 0;
    }

    now = (long long)time(NULL);
    if (now <= 0 || state.coin_deadline <= now) {
            fprintf(stderr,
            "Recovery: deadline tidak valid atau sudah lewat.\n");
            return -1;
    }

    remaining = state.coin_deadline - now;

    if (remaining > MAX_DURATION) {
        fprintf(stderr, "Recovery: sisa deadline melebihi batas; TX_LOW tetap berhenti.\n");
        return -1;
    }

    snprintf(command, sizeof(command),
             "/root/tx_low --start-for %d >/dev/null 2>&1 &",
             (int)remaining);
    if (tx_low_control(command) < 0) {
        fprintf(stderr, "Recovery: gagal menjalankan TX_LOW.\n");
        return -1;
    }
    if (tx_low_wait_ready() < 0) {
        fprintf(stderr,
                "Recovery: TX_LOW gagal mencapai READY.\n");
        tx_low_control(TX_LOW_STOP);
        return -1;
    }

    printf("Recovery: TX_LOW dimulai kembali selama %d detik.\n",
           (int)remaining);
    return 0;
}


static void handle_commit(
    const char *ip,
    const char *mac,
    char *response,
    size_t response_size
)
{
    struct in_addr addr;

    if (inet_pton(AF_INET, ip, &addr) != 1 || !valid_mac(mac)) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"invalid_identity\"}\n");
        return;
    }

    /* Event lock mencegah event koin masuk di tengah COMMIT. */
    int event_lockfd = open(LOCK_FILE, O_CREAT | O_RDWR, 0600);
    if (event_lockfd < 0) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"event_lock_failed\"}\n");
        return;
    }

    while (flock(event_lockfd, LOCK_EX) < 0) {
        if (errno == EINTR)
            continue;
        close(event_lockfd);
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"event_lock_failed\"}\n");
        return;
    }

    if (flush_event_queue() < 0) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"event_flush_failed\"}\n");
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return;
    }

    int state_lockfd = lock_payment_state();
    if (state_lockfd < 0) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"state_lock_failed\"}\n");
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return;
    }

    PaymentState state;
    if (load_state(&state) < 0) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"state_read_failed\"}\n");
        unlock_payment_state(state_lockfd);
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return;
    }

    /* COMMIT ulang idempotent, tetapi tetap harus memastikan STOP berhasil. */
    if (state.committed == 1 || state.committed == 2) {
        if (strcmp(state.owner_ip, ip) != 0 ||
            strcasecmp(state.owner_mac, mac) != 0) {
            snprintf(response, response_size,
                     "{\"success\":false,"
                     "\"error\":\"session_owner_mismatch\"}\n");
            unlock_payment_state(state_lockfd);
            flock(event_lockfd, LOCK_UN);
            close(event_lockfd);
            return;
        }

        long long units = state.paid_amount / 500;
        if (state.paid_amount <= 0 || state.paid_amount % 500 != 0 ||
            units > LLONG_MAX / 1800 || state.committed_at <= 0 ||
            state.expires_at <= state.committed_at) {
            snprintf(response, response_size,
                     "{\"success\":false,"
                     "\"error\":\"committed_state_invalid\"}\n");
            unlock_payment_state(state_lockfd);
            flock(event_lockfd, LOCK_UN);
            close(event_lockfd);
            return;
        }

        int committed = state.committed;
        long long paid_amount = state.paid_amount;
        long long duration_minutes = units * 30;
        long long expires_at = state.expires_at;
        unlock_payment_state(state_lockfd);

        if (tx_low_control(TX_LOW_STOP) < 0) {
            snprintf(response, response_size,
                     "{\"success\":false,"
                     "\"error\":\"tx_low_stop_failed\","
                     "\"committed\":%d,\"paid_amount\":%lld}\n",
                     committed, paid_amount);
            flock(event_lockfd, LOCK_UN);
            close(event_lockfd);
            return;
        }

        snprintf(response, response_size,
                 "{\"success\":true,"
                 "\"action\":\"already_committed\","
                 "\"committed\":%d,\"paid_amount\":%lld,"
                 "\"duration_minutes\":%lld,\"expires_at\":%lld}\n",
                 committed, paid_amount, duration_minutes, expires_at);
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return;
    }

    if (!state.active) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"no_active_session\"}\n");
        unlock_payment_state(state_lockfd);
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return;
    }

    if (strcmp(state.owner_ip, ip) != 0 ||
        strcasecmp(state.owner_mac, mac) != 0) {
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"session_owner_mismatch\"}\n");
        unlock_payment_state(state_lockfd);
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return;
    }

    if (state.balance <= 0 || state.balance % 500 != 0) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"invalid_balance\"}\n");
        unlock_payment_state(state_lockfd);
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return;
    }

    long long units = state.balance / 500;
    if (units > LLONG_MAX / 1800) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"duration_overflow\"}\n");
        unlock_payment_state(state_lockfd);
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return;
    }

    long long duration_seconds = units * 1800;
    long long duration_minutes = units * 30;
    long long now = (long long)time(NULL);
    if (now <= 0 || now > LLONG_MAX - duration_seconds) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"clock_error\"}\n");
        unlock_payment_state(state_lockfd);
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return;
    }

    state.paid_amount = state.balance;
    state.committed_at = now;
    state.expires_at = now + duration_seconds;
    state.balance = 0;
    state.active = 0;
    state.coin_deadline = 0;
    state.committed = 1;

    if (save_state(&state) < 0) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"state_save_failed\"}\n");
        unlock_payment_state(state_lockfd);
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return;
    }

    int committed = state.committed;
    long long paid_amount = state.paid_amount;
    long long expires_at = state.expires_at;
    unlock_payment_state(state_lockfd);

    /* committed sudah persisten; kegagalan STOP tidak membatalkan pembayaran. */
    if (tx_low_control(TX_LOW_STOP) < 0) {
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"tx_low_stop_failed\","
                 "\"committed\":%d,\"paid_amount\":%lld}\n",
                 committed, paid_amount);
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return;
    }

    snprintf(response, response_size,
             "{\"success\":true,\"action\":\"committed\","
             "\"committed\":%d,\"paid_amount\":%lld,"
             "\"duration_minutes\":%lld,\"expires_at\":%lld}\n",
             committed, paid_amount, duration_minutes, expires_at);

    flock(event_lockfd, LOCK_UN);
    close(event_lockfd);
}

static void handle_ack(
    const char *ip,
    const char *mac,
    char *response,
    size_t response_size
)
{
    struct in_addr addr;

    if (inet_pton(AF_INET, ip, &addr) != 1 ||
        !valid_mac(mac)) {
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"invalid_identity\"}\n");
        return;
    }

    int lockfd = lock_payment_state();

    if (lockfd < 0) {
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"state_lock_failed\"}\n");
        return;
    }

    PaymentState state;

    if (load_state(&state) < 0) {
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"state_read_failed\"}\n");
        unlock_payment_state(lockfd);
        return;
    }

    if (strcmp(state.owner_ip, ip) != 0 ||
        strcasecmp(state.owner_mac, mac) != 0) {
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"session_owner_mismatch\"}\n");

        unlock_payment_state(lockfd);
        return;
    }

    /*
     * ACK yang sama boleh dikirim ulang.
     */
    if (state.committed == 2) {
        snprintf(response, response_size,
                 "{\"success\":true,"
                 "\"action\":\"already_acknowledged\"}\n");

        unlock_payment_state(lockfd);
        return;
    }

    if (state.committed != 1) {
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"commit_not_pending\"}\n");

        unlock_payment_state(lockfd);
        return;
    }

    state.committed = 2;

    if (save_state(&state) < 0) {
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"state_save_failed\"}\n");

        unlock_payment_state(lockfd);
        return;
    }

    snprintf(response, response_size,
             "{\"success\":true,"
             "\"action\":\"acknowledged\","
             "\"committed\":2}\n");

    unlock_payment_state(lockfd);
}


static void handle_cancel(
    const char *ip,
    const char *mac,
    char *response,
    size_t response_size
)
{
    struct in_addr addr;
    if (inet_pton(AF_INET, ip, &addr) != 1 || !valid_mac(mac)) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"invalid_identity\"}\n");
        return;
    }

    int event_lockfd = open(LOCK_FILE, O_CREAT | O_RDWR, 0600);
    if (event_lockfd < 0) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"event_lock_failed\"}\n");
        return;
    }

    while (flock(event_lockfd, LOCK_EX) < 0) {
        if (errno == EINTR)
            continue;
        close(event_lockfd);
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"event_lock_failed\"}\n");
        return;
    }

    if (flush_event_queue() < 0) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"event_flush_failed\"}\n");
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return;
    }

    int state_lockfd = lock_payment_state();
    if (state_lockfd < 0) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"state_lock_failed\"}\n");
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return;
    }

    PaymentState state;
    if (load_state(&state) < 0) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"state_read_failed\"}\n");
        unlock_payment_state(state_lockfd);
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return;
    }

    if (state.committed != 0) {
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"committed_session_protected\"}\n");
        unlock_payment_state(state_lockfd);
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return;
    }

    if (!state.active) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"no_active_session\"}\n");
        unlock_payment_state(state_lockfd);
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return;
    }

    if (strcmp(state.owner_ip, ip) != 0 ||
        strcasecmp(state.owner_mac, mac) != 0) {
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"session_owner_mismatch\"}\n");
        unlock_payment_state(state_lockfd);
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return;
    }

    long long original_deadline = state.coin_deadline;
    unlock_payment_state(state_lockfd);

    /* STOP harus berhasil sebelum saldo/sesi dihapus. */
    if (tx_low_control(TX_LOW_STOP) < 0) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"tx_low_stop_failed\"}\n");
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return;
    }

    state_lockfd = lock_payment_state();
    if (state_lockfd < 0) {
        if (tx_low_start_for_deadline(original_deadline) < 0)
            fprintf(stderr, "CANCEL: pemulihan TX_LOW setelah lock gagal.\n");
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"state_lock_failed_after_stop\"}\n");
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return;
    }

    if (load_state(&state) < 0) {
        unlock_payment_state(state_lockfd);
        if (tx_low_start_for_deadline(original_deadline) < 0)
            fprintf(stderr, "CANCEL: pemulihan TX_LOW setelah read gagal.\n");
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"state_read_failed_after_stop\"}\n");
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return;
    }

    if (!state.active || state.committed != 0 ||
        strcmp(state.owner_ip, ip) != 0 ||
        strcasecmp(state.owner_mac, mac) != 0) {
        unlock_payment_state(state_lockfd);
        if (tx_low_start_for_deadline(original_deadline) < 0)
            fprintf(stderr, "CANCEL: pemulihan TX_LOW setelah state berubah gagal.\n");
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"session_changed_after_stop\"}\n");
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return;
    }

    state.active = 0;
    state.balance = 0;
    state.started_at = 0;
    state.expires_at = 0;
    state.coin_deadline = 0;
    strcpy(state.owner_ip, "-");
    strcpy(state.owner_mac, "-");
    state.committed = 0;
    state.paid_amount = 0;
    state.committed_at = 0;

    /* last_event_id sengaja dipertahankan. */
    if (save_state(&state) < 0) {
        unlock_payment_state(state_lockfd);
        if (tx_low_start_for_deadline(original_deadline) < 0) {
            fprintf(stderr,
                    "CANCEL: state save gagal dan TX_LOW tidak dapat dipulihkan.\n");
            snprintf(response, response_size,
                     "{\"success\":false,"
                     "\"error\":\"state_save_failed_tx_low_restore_failed\"}\n");
        } else {
            snprintf(response, response_size,
                     "{\"success\":false,\"error\":\"state_save_failed\"}\n");
        }
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return;
    }

    snprintf(response, response_size,
             "{\"success\":true,\"action\":\"cancelled\","
             "\"last_event_id\":%llu}\n",
             state.last_event_id);

    unlock_payment_state(state_lockfd);
    flock(event_lockfd, LOCK_UN);
    close(event_lockfd);
}

int main(void)
{
    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);
    signal(SIGPIPE, SIG_IGN);

    if (read_coin_window_duration() < 0) {
        fprintf(stderr,
                "Konfigurasi TX_LOW_DURATION tidak valid!\n");
        return 1;
    }

    printf("Coin window duration: %d detik\n",
           coin_window_duration);
        
    printf("================================\n");
    printf("       PAYMENTD STAGE A\n");
    printf("================================\n");
    printf("Event   : %s\n", EVENT_FILE);
    printf("Pending : %s\n", PENDING_FILE);
    printf("Bad     : %s\n", BAD_FILE);
    printf("State   : %s\n", STATE_FILE);
    printf("Lock    : %s\n", LOCK_FILE);
    printf("State Lock: %s\n", STATE_LOCK_FILE);
    printf("--------------------------------\n");

    PaymentState state;

    int lockfd = lock_payment_state();

    if (lockfd < 0) {
        fprintf(stderr, "Gagal mengunci state pembayaran!\n");
        return 1;
    }

    int load_result = load_state(&state);

    unlock_payment_state(lockfd);

    if (load_result < 0) {
        fprintf(stderr, "State pembayaran rusak atau tidak valid!\n");
        return 1;
    }

    printf("Last event ID: %llu\n", state.last_event_id);

    int socket_fd = setup_socket();

    if (socket_fd < 0)
        return 1;

    
    if (recover_tx_low() < 0) {
        fprintf(stderr,
                "Paymentd: recovery TX_LOW gagal; daemon dibatalkan.\n");
        close(socket_fd);
        unlink(SOCKET_FILE);
        return 1;
    }
    printf("Sistem siap memproses antrean.\n");
    fflush(stdout);

    while (running) {
        expire_payment_session();

        serve_socket_once(socket_fd);

        if (access(PENDING_FILE, F_OK) == 0) {
            if (process_pending() < 0) {
                fprintf(stderr,
                        "Pemrosesan pending gagal, akan dicoba kembali.\n");
            }
        } else {
            int rotated = rotate_queue();

            if (rotated > 0) {
                if (process_pending() < 0) {
                    fprintf(stderr,
                            "Pemrosesan pending gagal, akan dicoba kembali.\n");
                }
            } else if (rotated < 0) {
                fprintf(stderr,
                        "Rotasi antrean gagal, akan dicoba kembali.\n");
            }
        }

        sleep(1);
    }

    tx_low_control(TX_LOW_STOP);
    close(socket_fd);
    unlink(SOCKET_FILE);

    printf("Paymentd berhenti.\n");
    return 0;
    
}
