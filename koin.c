
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <termios.h>
#include <poll.h>
#include <time.h>
#include <signal.h>
#include <errno.h>
#include <ctype.h>
#include <limits.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/time.h>

#define SOCKET_FILE "/tmp/paymentd.sock"
#define SOCKET_BUFFER 256

#define CONFIG_FILE "/etc/coinpulse/koin.conf"
#define MAX_LINE 256
#define SLOT_KOIN 6

typedef struct {
    char port[128];
    char json_file[128];
    char event_file[128];
    char seq_file[128];
    char lock_file[128];
    int baudrate;
    int jeda_ms;
    long long nominal[SLOT_KOIN];
} Config;

static volatile sig_atomic_t berjalan = 1;

static long long saldo = 0;
static long long total_transaksi = 0;
static long long nominal_terakhir = 0;
static long long event_id = 0;
static int pulsa_terakhir = 0;

static void hentikan(int sig)
{
    (void)sig;
    berjalan = 0;
}

static long long waktu_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);

    return (long long)t.tv_sec * 1000 +
           t.tv_nsec / 1000000;
}

static char *trim(char *s)
{
    while (isspace((unsigned char)*s))
        s++;

    char *akhir = s + strlen(s);

    while (akhir > s &&
           isspace((unsigned char)akhir[-1]))
        akhir--;

    *akhir = '\0';

    return s;
}

static speed_t baud_constant(int baud)
{
    switch (baud) {
        case 1200: return B1200;
        case 2400: return B2400;
        case 4800: return B4800;
        case 9600: return B9600;
        case 19200: return B19200;
        case 38400: return B38400;
        case 57600: return B57600;
        case 115200: return B115200;
        default: return 0;
    }
}

static void config_default(Config *c)
{
    memset(c, 0, sizeof(*c));

    snprintf(c->port, sizeof(c->port),
             "/dev/ttyUSB0");

    snprintf(c->json_file, sizeof(c->json_file),
             "/tmp/koin.json");

    snprintf(c->event_file, sizeof(c->event_file),
             "/tmp/coin-events.log");

    snprintf(c->seq_file, sizeof(c->seq_file),
             "/tmp/coin-event-seq");

    snprintf(c->lock_file, sizeof(c->lock_file),
             "/tmp/coin-events.lock");

    c->baudrate = 1200;
    c->jeda_ms = 400;

    c->nominal[0] = 500;
    c->nominal[1] = 500;
    c->nominal[2] = 1000;
}

static int load_config(Config *c)
{
    FILE *f = fopen(CONFIG_FILE, "r");

    if (!f) {
        perror("Gagal membuka koin.conf");
        return -1;
    }

    char line[MAX_LINE];

    while (fgets(line, sizeof(line), f)) {

        char *p = trim(line);

        if (*p == '\0' || *p == '#' || *p == ';')
            continue;

        char *eq = strchr(p, '=');

        if (!eq)
            continue;

        *eq = '\0';

        char *key = trim(p);
        char *value = trim(eq + 1);

        if (strcmp(key, "PORT") == 0) {

            if (strlen(value) >= sizeof(c->port))
                goto invalid;

            snprintf(c->port, sizeof(c->port), "%s", value);

        } else if (strcmp(key, "JSON_FILE") == 0) {

            if (strlen(value) >= sizeof(c->json_file))
                goto invalid;

            snprintf(c->json_file,
                     sizeof(c->json_file), "%s", value);

        } else if (strcmp(key, "EVENT_FILE") == 0) {

            if (strlen(value) >= sizeof(c->event_file))
                goto invalid;

            snprintf(c->event_file,
                     sizeof(c->event_file), "%s", value);

        } else if (strcmp(key, "SEQ_FILE") == 0) {

            if (strlen(value) >= sizeof(c->seq_file))
                goto invalid;

            snprintf(c->seq_file,
                     sizeof(c->seq_file), "%s", value);

        } else if (strcmp(key, "LOCK_FILE") == 0) {

            if (strlen(value) >= sizeof(c->lock_file))
                goto invalid;

            snprintf(c->lock_file,
                     sizeof(c->lock_file), "%s", value);

        } else if (strcmp(key, "BAUDRATE") == 0) {

            c->baudrate = atoi(value);

        } else if (strcmp(key, "JEDA_MS") == 0) {

            c->jeda_ms = atoi(value);

        } else {

            for (int i = 0; i < SLOT_KOIN; i++) {

                char nama[16];

                snprintf(nama, sizeof(nama),
                         "PULSA_%d", i + 1);

                if (strcmp(key, nama) == 0) {
                    char *end;
                    errno = 0;

                    long long n = strtoll(value, &end, 10);

                    if (errno || end == value ||
                        *trim(end) != '\0' || n < 0)
                        goto invalid;

                    c->nominal[i] = n;
                    break;
                }
            }
        }
    }

    fclose(f);

    if (!baud_constant(c->baudrate)) {
        fprintf(stderr, "Baud rate tidak didukung\n");
        return -1;
    }

    if (c->jeda_ms < 50 || c->jeda_ms > 10000) {
        fprintf(stderr, "JEDA_MS harus 50-10000\n");
        return -1;
    }

    if (!c->port[0] || !c->json_file[0] ||
        !c->event_file[0] || !c->seq_file[0] ||
        !c->lock_file[0]) {
        fprintf(stderr, "Konfigurasi path kosong\n");
        return -1;
    }

    return 0;

invalid:
    fprintf(stderr, "Konfigurasi tidak valid!\n");
    fclose(f);
    return -1;
}

/* Menulis seluruh buffer, termasuk jika write hanya sebagian */
static int write_all(int fd, const char *data, size_t len)
{
    size_t pos = 0;

    while (pos < len) {
        ssize_t n = write(fd, data + pos, len - pos);

        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }

        if (n == 0)
            return -1;

        pos += (size_t)n;
    }

    return 0;
}

/* Menyimpan nomor event secara atomik */
static int simpan_sequence(const Config *c, long long id)
{
    char temp[256];
    char data[64];

    if (snprintf(temp, sizeof(temp), "%s.tmp",
                 c->seq_file) >= (int)sizeof(temp))
        return -1;

    int len = snprintf(data, sizeof(data), "%lld\n", id);

    if (len < 0 || len >= (int)sizeof(data))
        return -1;

    int fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC, 0600);

    if (fd < 0) {
        perror("Gagal membuat sequence");
        return -1;
    }

    int ok = write_all(fd, data, (size_t)len);

    if (ok == 0 && fsync(fd) != 0)
        ok = -1;

    if (close(fd) != 0)
        ok = -1;

    if (ok != 0 || rename(temp, c->seq_file) != 0) {
        perror("Gagal menyimpan sequence");
        unlink(temp);
        return -1;
    }

    return 0;
}

/* Membaca nomor event terakhir */
static int baca_sequence(const Config *c, long long *id)
{
    *id = 0;

    FILE *f = fopen(c->seq_file, "r");

    if (!f) {
        if (errno == ENOENT)
            return 0;

        perror("Gagal membaca sequence");
        return -1;
    }

    char buffer[64];
    char *end;

    if (!fgets(buffer, sizeof(buffer), f)) {
        fclose(f);
        fprintf(stderr, "Sequence kosong atau rusak\n");
        return -1;
    }

    errno = 0;
    long long n = strtoll(buffer, &end, 10);

    while (isspace((unsigned char)*end))
        end++;

    if (errno || end == buffer || *end != '\0' || n < 0) {
        fclose(f);
        fprintf(stderr, "Sequence tidak valid\n");
        return -1;
    }

    fclose(f);
    *id = n;

    return 0;
}

/*
 * Mencatat satu event.
 * Lock yang sama wajib digunakan backend.
 */
static int catat_event(const Config *c,
                       long long nominal,
                       int pulsa,
                       long long *hasil_id)
{
    int lockfd = open(c->lock_file, O_CREAT | O_RDWR, 0600);

    if (lockfd < 0) {
        perror("Gagal membuka lock");
        return -1;
    }

    while (flock(lockfd, LOCK_EX) < 0) {
        if (errno == EINTR)
            continue;

        perror("Gagal mengunci event");
        close(lockfd);
        return -1;
    }

    long long id = 0;

    if (baca_sequence(c, &id) != 0)
        goto gagal;

    if (id == LLONG_MAX) {
        fprintf(stderr, "Batas event ID tercapai\n");
        goto gagal;
    }

    id++;

    /*
     * Reservasi ID terlebih dahulu.
     * Jika penulisan event gagal, ID boleh terlewat,
     * tetapi tidak akan digunakan ulang.
     */
    if (simpan_sequence(c, id) != 0)
        goto gagal;

    char event[256];

    int len = snprintf(event, sizeof(event),
        "{\"id\":%lld,\"time\":%lld,"
        "\"nominal\":%lld,\"pulsa\":%d}\n",
        id, (long long)time(NULL), nominal, pulsa);

    if (len < 0 || len >= (int)sizeof(event)) {
        fprintf(stderr, "Data event terlalu panjang\n");
        goto gagal;
    }

    int fd = open(c->event_file,
                  O_WRONLY | O_CREAT | O_APPEND, 0600);

    if (fd < 0) {
        perror("Gagal membuka event log");
        goto gagal;
    }

    int ok = write_all(fd, event, (size_t)len);

    if (ok == 0 && fsync(fd) != 0)
        ok = -1;

    if (close(fd) != 0)
        ok = -1;

    if (ok != 0) {
        perror("Gagal menulis event");
        goto gagal;
    }

    *hasil_id = id;

    flock(lockfd, LOCK_UN);
    close(lockfd);

    return 0;

gagal:
    flock(lockfd, LOCK_UN);
    close(lockfd);
    return -1;
}

static int buka_serial(const Config *c)
{
    int fd = open(c->port, O_RDONLY | O_NOCTTY);

    if (fd < 0) {
        perror("Gagal membuka serial");
        return -1;
    }

    struct termios tty;

    if (tcgetattr(fd, &tty) != 0) {
        perror("tcgetattr");
        close(fd);
        return -1;
    }

    cfmakeraw(&tty);

    speed_t baud = baud_constant(c->baudrate);

    cfsetispeed(&tty, baud);
    cfsetospeed(&tty, baud);

    tty.c_cflag |= CLOCAL | CREAD;
    tty.c_cflag &= ~CSTOPB;
    tty.c_cflag &= ~PARENB;
    tty.c_cflag = (tty.c_cflag & ~CSIZE) | CS8;

    tty.c_cc[VMIN] = 1;
    tty.c_cc[VTIME] = 0;

    if (tcsetattr(fd, TCSANOW, &tty) != 0) {
        perror("tcsetattr");
        close(fd);
        return -1;
    }

    tcflush(fd, TCIFLUSH);

    return fd;
}

static void tulis_json(FILE *f)
{
    fprintf(f,
        "{\n"
        "  \"success\": true,\n"
        "  \"saldo\": %lld,\n"
        "  \"nominal_terakhir\": %lld,\n"
        "  \"pulsa_terakhir\": %d,\n"
        "  \"total_transaksi\": %lld,\n"
        "  \"event_id\": %lld\n"
        "}\n",
        saldo,
        nominal_terakhir,
        pulsa_terakhir,
        total_transaksi,
        event_id
    );
}

static void simpan_json(const Config *c)
{
    char temp[256];

    if (snprintf(temp, sizeof(temp), "%s.tmp",
                 c->json_file) >= (int)sizeof(temp)) {
        fprintf(stderr, "Path JSON terlalu panjang\n");
        return;
    }

    FILE *f = fopen(temp, "w");

    if (!f) {
        perror("Gagal membuat JSON");
        return;
    }

    tulis_json(f);

    if (fclose(f) != 0) {
        perror("Gagal menulis JSON");
        unlink(temp);
        return;
    }

    if (rename(temp, c->json_file) != 0) {
        perror("Gagal memperbarui JSON");
        unlink(temp);
    }
}

// socket
static int setup_socket(void)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);

    if (fd < 0) {
        perror("Gagal membuat Unix socket");
        return -1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));

    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path),
             "%s", SOCKET_FILE);

    unlink(SOCKET_FILE);

    if (bind(fd, (struct sockaddr *)&addr,
             sizeof(addr)) < 0) {
        perror("Gagal bind socket");
        close(fd);
        return -1;
    }

    if (chmod(SOCKET_FILE, 0600) < 0) {
        perror("Gagal mengatur permission socket");
        close(fd);
        unlink(SOCKET_FILE);
        return -1;
    }

    if (listen(fd, 4) < 0) {
        perror("Gagal listen socket");
        close(fd);
        unlink(SOCKET_FILE);
        return -1;
    }

    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0)
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    printf("Unix socket aktif: %s\n", SOCKET_FILE);
    fflush(stdout);

    return fd;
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

    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
               &timeout, sizeof(timeout));

    char request[SOCKET_BUFFER];
    char response[SOCKET_BUFFER];

    ssize_t n = read(client, request, sizeof(request) - 1);

    if (n <= 0) {
        close(client);
        return;
    }

    request[n] = '\0';

    request[strcspn(request, "\r\n")] = '\0';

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
                    "\"expires_at\":%lld}\n",
                    state.active,
                    state.balance,
                    state.last_event_id,
                    state.started_at,
                    state.expires_at);
            } else {
                snprintf(response, sizeof(response),
                    "{\"success\":false,"
                    "\"error\":\"state_read_failed\"}\n");
            }

            unlock_payment_state(lockfd);
        }

    } else {

        snprintf(response, sizeof(response),
                 "{\"success\":false,"
                 "\"error\":\"unknown_command\"}\n");
    }

    write_all(client, response, strlen(response));
    close(client);
}


int main(void)
{
    signal(SIGINT, hentikan);
    signal(SIGTERM, hentikan);

    Config cfg;
    config_default(&cfg);

    if (load_config(&cfg) != 0)
        return 1;

    int fd = buka_serial(&cfg);

    if (fd < 0)
        return 1;

    simpan_json(&cfg);

    printf("================================\n");
    printf("       OPENWRT COINPULSE V2\n");
    printf("================================\n");

    printf("Port     : %s\n", cfg.port);
    printf("Baudrate : %d\n", cfg.baudrate);
    printf("Jeda     : %d ms\n", cfg.jeda_ms);
    printf("JSON     : %s\n", cfg.json_file);
    printf("EVENT    : %s\n", cfg.event_file);
    printf("SEQUENCE : %s\n", cfg.seq_file);
    printf("LOCK     : %s\n", cfg.lock_file);

    printf("--------------------------------\n");

    for (int i = 0; i < SLOT_KOIN; i++) {
        printf("Pulsa %d  : Rp%lld\n",
               i + 1, cfg.nominal[i]);
    }

    printf("--------------------------------\n");
    printf("Sistem siap menerima koin...\n\n");
    fflush(stdout);

    struct pollfd pfd = {
        .fd = fd,
        .events = POLLIN
    };

    int pulsa = 0;
    long long terakhir = 0;

    while (berjalan) {

        int hasil = poll(&pfd, 1, 50);

        if (hasil < 0) {
            if (errno == EINTR)
                continue;

            perror("poll");
            break;
        }

        if (hasil > 0) {

            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                fprintf(stderr, "Koneksi serial terputus\n");
                break;
            }

            if (pfd.revents & POLLIN) {

                unsigned char data;

                if (read(fd, &data, 1) == 1 &&
                    data == 0x00) {

                    pulsa++;
                    terakhir = waktu_ms();
                }
            }
        }

        if (pulsa > 0 &&
            waktu_ms() - terakhir >= cfg.jeda_ms) {

            long long nominal = 0;

            if (pulsa >= 1 && pulsa <= SLOT_KOIN)
                nominal = cfg.nominal[pulsa - 1];

            if (nominal > 0) {

                long long id_baru = 0;

                if (catat_event(&cfg, nominal,
                                pulsa, &id_baru) == 0) {

                    saldo += nominal;
                    total_transaksi++;

                    nominal_terakhir = nominal;
                    pulsa_terakhir = pulsa;
                    event_id = id_baru;

                    simpan_json(&cfg);

                    printf("Koin masuk: Rp%lld\n", nominal);
                    printf("Event ID  : %lld\n", event_id);

                    tulis_json(stdout);
                    printf("\n");

                } else {
                    fprintf(stderr,
                        "GAGAL MENCATAT KOIN Rp%lld!\n",
                        nominal);
                }

            } else {

                printf("Pulsa tidak dikenal: %d\n\n", pulsa);
            }

            fflush(stdout);
            pulsa = 0;
        }
    }

    close(fd);

    printf("\nCoinPulse dihentikan.\n");

    return 0;
}
