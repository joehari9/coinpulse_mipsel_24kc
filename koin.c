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

#define CONFIG_FILE "/etc/coinpulse/koin.conf"
#define MAX_LINE 256
#define SLOT_KOIN 6

typedef struct {
    char port[128];
    char json_file[128];
    int baudrate;
    int jeda_ms;
    long long nominal[SLOT_KOIN];
} Config;

static volatile sig_atomic_t berjalan = 1;

static long long saldo = 0;
static long long total_transaksi = 0;
static long long nominal_terakhir = 0;
static int pulsa_terakhir = 0;


static void tulis_json(FILE *f)
{
    fprintf(f,
        "{\n"
        "  \"success\": true,\n"
        "  \"saldo\": %lld,\n"
        "  \"nominal_terakhir\": %lld,\n"
        "  \"pulsa_terakhir\": %d,\n"
        "  \"total_transaksi\": %lld\n"
        "}\n",
        saldo,
        nominal_terakhir,
        pulsa_terakhir,
        total_transaksi
    );
}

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

    if (!c->port[0] || !c->json_file[0]) {
        fprintf(stderr, "PORT atau JSON_FILE kosong\n");
        return -1;
    }

    return 0;

invalid:
    fprintf(stderr, "Konfigurasi tidak valid!\n");
    fclose(f);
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

static void simpan_json(const Config *c)
{
    char temp[256];

    if (snprintf(temp, sizeof(temp),
             "%s.tmp", c->json_file) >= (int)sizeof(temp)) {
        fprintf(stderr, "Path JSON terlalu panjang\n");
        return;
    }

    FILE *f = fopen(temp, "w");

    if (!f) {
        perror("Gagal membuat JSON");
        return;
    }

    fprintf(f,
        "{\n"
        "  \"success\": true,\n"
        "  \"saldo\": %lld,\n"
        "  \"nominal_terakhir\": %lld,\n"
        "  \"pulsa_terakhir\": %d,\n"
        "  \"total_transaksi\": %lld\n"
        "}\n",
        saldo,
        nominal_terakhir,
        pulsa_terakhir,
        total_transaksi
    );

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
    printf("       OPENWRT COINPULSE\n");
    printf("================================\n");

    printf("Port     : %s\n", cfg.port);
    printf("Baudrate : %d\n", cfg.baudrate);
    printf("Jeda     : %d ms\n", cfg.jeda_ms);
    printf("JSON     : %s\n", cfg.json_file);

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

                saldo += nominal;
                total_transaksi++;

                nominal_terakhir = nominal;
                pulsa_terakhir = pulsa;

                simpan_json(&cfg);

                printf("Koin masuk: Rp%lld (%d pulsa)\n",
                       nominal, pulsa);

                printf("Total saldo: Rp%lld\n\n", saldo);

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
