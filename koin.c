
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
#include <sys/stat.h>

#include "coinpulse_paths.h"


#define CONFIG_FILE "/etc/coinpulse/koin.conf"
#define MAX_LINE 256
#define SLOT_KOIN 6

typedef struct {
    char port[128];
    char json_file[128];
    char event_file[128];
    char seq_file[128];
    char lock_file[128];
    char intent_file[128];
    char intent_temp_file[128];
    char pending_file[128];
    char bad_file[128];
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
             EVENT_FILE);

    snprintf(c->seq_file, sizeof(c->seq_file),
             SEQ_FILE);

    snprintf(c->lock_file, sizeof(c->lock_file),
             LOCK_FILE);
    snprintf(c->intent_file, sizeof(c->intent_file), INTENT_FILE);
    snprintf(c->intent_temp_file, sizeof(c->intent_temp_file), INTENT_TEMP_FILE);
    snprintf(c->pending_file, sizeof(c->pending_file), PENDING_FILE);
    snprintf(c->bad_file, sizeof(c->bad_file), BAD_FILE);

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

    /* Nominal koin aktif harus mengikuti satuan pembayaran Rp500. */
    for (int i = 0; i < SLOT_KOIN; i++) {
        if (c->nominal[i] != 0 &&
            (c->nominal[i] < 500 || c->nominal[i] % 500 != 0)) {
            fprintf(stderr,
                    "PULSA_%d harus 0 atau kelipatan Rp500\n", i + 1);
            return -1;
        }
    }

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
        !c->lock_file[0] || !c->intent_file[0] ||
        !c->intent_temp_file[0] || !c->pending_file[0] ||
        !c->bad_file[0]) {
        fprintf(stderr, "Konfigurasi path kosong\n");
        return -1;
    }

    /*
     * Semua produsen event harus memakai lokasi yang sama dengan paymentd.
     * Path alternatif berisiko membuat event masuk ke antrean yang tidak
     * pernah dibaca backend.
     */
    if (strcmp(c->event_file, EVENT_FILE) != 0 ||
        strcmp(c->seq_file, SEQ_FILE) != 0 ||
        strcmp(c->lock_file, LOCK_FILE) != 0) {
        fprintf(stderr,
                "EVENT_FILE, SEQ_FILE, dan LOCK_FILE harus memakai "
                "path bersama CoinPulse.\n");
        return -1;
    }

    return 0;

invalid:
    fprintf(stderr, "Konfigurasi tidak valid!\n");
    fclose(f);
    return -1;
}

static int continue_pulse_loop(int running, int pending_pulses)
{
    return running || pending_pulses > 0;
}

/* Return 1 for a byte, 0 for EOF, 2 for EINTR, 3 for would-block, -1 for fatal errors. */
static int read_serial_byte(int fd, unsigned char *data)
{
    ssize_t n = read(fd, data, 1);
    if (n == 1) return 1;
    if (n == 0) return 0;
    if (errno == EINTR) return 2;
    if (errno == EAGAIN || errno == EWOULDBLOCK) return 3;
    return -1;
}

/* Return zero for an unknown/disabled pulse count; never guess a denomination. */
static long long nominal_for_pulses(const Config *c, int pulsa)
{
    if (pulsa < 1 || pulsa > SLOT_KOIN)
        return 0;
    return c->nominal[pulsa - 1];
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

/*
 * A crash before sequence rename can leave a stale regular temp file.
 * The caller holds the shared event lock, so no other sequence writer can
 * own this path. Never follow or automatically remove symlinks/directories.
 */
static int sequence_temp_recover(const char *temp)
{
    struct stat st;

    if (lstat(temp, &st) < 0)
        return errno == ENOENT ? 0 : -1;

    if (!S_ISREG(st.st_mode)) {
        errno = EINVAL;
        return -1;
    }

    if (unlink(temp) < 0)
        return -1;

    return coinpulse_sync_parent(temp);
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

    /*
     * Recover only a stale regular temp left by an interrupted prior write.
     * Unexpected object types remain untouched and fail closed.
     */
    if (sequence_temp_recover(temp) < 0) {
        perror("Gagal memulihkan sequence sementara");
        return -1;
    }

    int fd = open(temp, O_WRONLY | O_CREAT | O_EXCL, 0600);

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

    if (coinpulse_sync_parent(c->seq_file) < 0) {
        perror("Gagal menyinkronkan direktori sequence");
        return -1;
    }

    return 0;
}

/* Membaca nomor event terakhir */
static int baca_sequence(const Config *c, long long *id)
{
    *id = 0;

    int fd = open(c->seq_file, O_RDONLY | O_NOFOLLOW);

    if (fd < 0) {
        /*
         * Sequence yang hilang tidak boleh dianggap sebagai instalasi
         * pertama: ID yang pernah direservasi mungkin sudah hilang.
         * Provisioning awal harus membuat file sequence secara eksplisit.
         */
        if (errno == ENOENT)
            fprintf(stderr,
                    "Sequence tidak ditemukan; provisioning diperlukan\\n");
        else
            perror("Gagal membaca sequence");
        return -1;
    }

    struct stat st;
    if (fstat(fd, &st) < 0) {
        int saved_errno = errno;
        close(fd);
        errno = saved_errno;
        perror("Gagal memeriksa sequence");
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        errno = EINVAL;
        fprintf(stderr, "Sequence bukan regular file\\n");
        return -1;
    }

    FILE *f = fdopen(fd, "r");
    if (!f) {
        int saved_errno = errno;
        close(fd);
        errno = saved_errno;
        perror("Gagal membuka stream sequence");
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

    /*
     * File sequence harus berisi tepat satu angka.
     * Jangan abaikan baris tambahan: data rusak tidak boleh
     * menyebabkan event ID lama dipakai ulang.
     */
    int ch;
    while ((ch = fgetc(f)) != EOF) {
        if (!isspace((unsigned char)ch)) {
            fclose(f);
            fprintf(stderr, "Sequence memiliki data tambahan\n");
            return -1;
        }
    }

    if (ferror(f)) {
        fclose(f);
        perror("Gagal membaca sisa sequence");
        return -1;
    }

    fclose(f);
    *id = n;

    return 0;
}

/*
 * Recover a torn final append while the shared event lock is held.
 * A complete JSON record missing only its newline is completed in place.
 * An incomplete tail is durably quarantined before it is removed.
 */
static int event_tail_is_complete(const char *tail, size_t len)
{
    char input[256];
    char canonical[256];
    unsigned long long id;
    long long timestamp, nominal;
    int pulses, used = -1;
    int n;

    if (len == 0 || len >= sizeof(input) || tail[len - 1] != '}')
        return 0;

    memcpy(input, tail, len);
    input[len] = '\0';

    if (sscanf(input,
               "{\"id\":%llu,\"time\":%lld,\"nominal\":%lld,\"pulsa\":%d}%n",
               &id, &timestamp, &nominal, &pulses, &used) != 4 ||
        used < 0 || (size_t)used != len ||
        id == 0 || id > (unsigned long long)LLONG_MAX ||
        timestamp <= 0 || nominal <= 0 || pulses <= 0)
        return 0;

    n = snprintf(canonical, sizeof(canonical),
                 "{\"id\":%llu,\"time\":%lld,\"nominal\":%lld,\"pulsa\":%d}",
                 id, timestamp, nominal, pulses);

    return n >= 0 && (size_t)n == len &&
           memcmp(canonical, tail, len) == 0;
}

static int recover_event_tail(int event_fd, const char *bad_path)
{
    struct stat st;
    char tail[256];
    off_t start;
    size_t scan, tail_offset = 0, tail_len;
    ssize_t got;
    int found_newline = 0;

    if (fstat(event_fd, &st) < 0 || !S_ISREG(st.st_mode))
        return -1;
    if (st.st_size == 0)
        return 0;

    char last;
    got = pread(event_fd, &last, 1, st.st_size - 1);
    if (got != 1)
        return -1;
    if (last == '\n')
        return 0;

    scan = st.st_size < (off_t)sizeof(tail) ?
           (size_t)st.st_size : sizeof(tail);
    start = st.st_size - (off_t)scan;
    got = pread(event_fd, tail, scan, start);
    if (got != (ssize_t)scan)
        return -1;

    for (size_t i = scan; i > 0; i--) {
        if (tail[i - 1] == '\n') {
            tail_offset = i;
            found_newline = 1;
            break;
        }
    }

    if (!found_newline && st.st_size > (off_t)sizeof(tail)) {
        errno = EOVERFLOW;
        return -1;
    }

    tail_len = scan - tail_offset;
    if (tail_len == 0)
        return 0;

    if (event_tail_is_complete(tail + tail_offset, tail_len)) {
        if (write_all(event_fd, "\n", 1) < 0 || fsync(event_fd) < 0)
            return -1;
        return 0;
    }

    int badfd = open(bad_path,
                     O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0600);
    if (badfd < 0)
        return -1;

    struct stat badst;
    int result = 0;
    if (fstat(badfd, &badst) < 0 || !S_ISREG(badst.st_mode))
        result = -1;
    if (result == 0 &&
        (write_all(badfd, tail + tail_offset, tail_len) < 0 ||
         write_all(badfd, "\n", 1) < 0 || fsync(badfd) < 0))
        result = -1;
    if (close(badfd) < 0)
        result = -1;
    if (result == 0 && coinpulse_sync_parent(bad_path) < 0)
        result = -1;
    if (result < 0)
        return -1;

    off_t truncate_at = start + (off_t)tail_offset;
    if (ftruncate(event_fd, truncate_at) < 0 || fsync(event_fd) < 0)
        return -1;

    return 0;
}


/* Durable event intent helpers. Caller holds the shared event lock. */
static int intent_path_state(const char *path)
{
    struct stat st;
    if (lstat(path, &st) == 0)
        return 1;
    return errno == ENOENT ? 0 : -1;
}

static int read_intent_record(const char *path, char *record, size_t cap,
                              unsigned long long *id)
{
    struct stat st;
    int fd;
    FILE *fp;
    int extra;
    size_t n;

    if (lstat(path, &st) < 0 || !S_ISREG(st.st_mode)) {
        errno = EINVAL;
        return -1;
    }
    fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0)
        return -1;
    fp = fdopen(fd, "r");
    if (!fp) {
        close(fd);
        return -1;
    }
    if (!fgets(record, (int)cap, fp)) {
        fclose(fp);
        errno = EINVAL;
        return -1;
    }
    n = strlen(record);
    extra = fgetc(fp);
    if (n < 2 || record[n - 1] != '\n' || extra != EOF || ferror(fp)) {
        fclose(fp);
        errno = EINVAL;
        return -1;
    }
    if (fclose(fp) != 0)
        return -1;
    if (!event_tail_is_complete(record, n - 1) ||
        sscanf(record, "{\"id\":%llu,", id) != 1 || *id == 0) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

static int intent_record_count(const char *path, const char *record,
                               unsigned long long wanted_id, int *count)
{
    struct stat st;
    int fd;
    FILE *fp;
    char line[256];
    if (lstat(path, &st) < 0)
        return errno == ENOENT ? 0 : -1;
    if (!S_ISREG(st.st_mode)) {
        errno = EINVAL;
        return -1;
    }
    fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0)
        return -1;
    fp = fdopen(fd, "r");
    if (!fp) {
        close(fd);
        return -1;
    }
    while (fgets(line, sizeof(line), fp)) {
        unsigned long long id = 0;
        if (sscanf(line, "{\"id\":%llu,", &id) == 1 &&
            id == wanted_id) {
            if (strcmp(line, record) != 0) {
                fclose(fp);
                errno = EEXIST;
                return -1;
            }
            (*count)++;
        }
    }
    int failed = ferror(fp);
    fclose(fp);
    return failed ? -1 : 0;
}

static int append_intent_record(const Config *c, const char *record)
{
    int fd = open(c->event_file,
                  O_RDWR | O_CREAT | O_APPEND | O_NOFOLLOW, 0600);
    int result;
    if (fd < 0)
        return -1;
    if (recover_event_tail(fd, c->bad_file) < 0) {
        close(fd);
        return -1;
    }
    result = write_all(fd, record, strlen(record));
    if (result == 0 && fsync(fd) < 0)
        result = -1;
    if (close(fd) < 0)
        result = -1;
    if (result == 0 && coinpulse_sync_parent(c->event_file) < 0)
        result = -1;
    return result;
}

static int create_event_intent_locked(const Config *c, const char *record)
{
    int fd = open(c->intent_temp_file,
                  O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    int result;
    if (fd < 0)
        return -1;
    result = write_all(fd, record, strlen(record));
    if (result == 0 && fsync(fd) < 0)
        result = -1;
    if (close(fd) < 0)
        result = -1;
    /* Never unlink a failed temp: it may contain the only complete intent. */
    if (result < 0)
        return -1;
    if (rename(c->intent_temp_file, c->intent_file) < 0)
        return -1;
    return coinpulse_sync_parent(c->intent_file);
}

static int recover_event_intent_locked(const Config *c)
{
    int temp_state = intent_path_state(c->intent_temp_file);
    int intent_state = intent_path_state(c->intent_file);
    char record[256];
    unsigned long long id = 0;
    long long sequence = -1;
    int count = 0;

    if (temp_state < 0 || intent_state < 0)
        return -1;
    if (temp_state && intent_state) {
        fprintf(stderr, "Intent dan temp sama-sama ada; audit manual.\n");
        errno = EEXIST;
        return -1;
    }
    if (temp_state) {
        if (read_intent_record(c->intent_temp_file, record,
                               sizeof(record), &id) < 0) {
            fprintf(stderr, "Intent temp parsial/rusak; dipertahankan.\n");
            return -1;
        }
        if (rename(c->intent_temp_file, c->intent_file) < 0 ||
            coinpulse_sync_parent(c->intent_file) < 0)
            return -1;
        intent_state = 1;
    }
    if (!intent_state)
        return 0;

    if (read_intent_record(c->intent_file, record, sizeof(record), &id) < 0)
        return -1;
    if (baca_sequence(c, &sequence) < 0)
        return -1;
    if (sequence != (long long)id && sequence != (long long)id - 1) {
        fprintf(stderr, "Sequence tidak cocok dengan intent; audit manual.\n");
        errno = EINVAL;
        return -1;
    }

    /* Repair/quarantine a torn active-log tail before exact-record matching. */
    int event_fd = open(c->event_file,
                        O_RDWR | O_CREAT | O_APPEND | O_NOFOLLOW, 0600);
    if (event_fd < 0)
        return -1;
    int tail_result = recover_event_tail(event_fd, c->bad_file);
    if (close(event_fd) < 0)
        tail_result = -1;
    if (tail_result < 0)
        return -1;

    if (intent_record_count(c->event_file, record, id, &count) < 0 ||
        intent_record_count(c->pending_file, record, id, &count) < 0 ||
        count > 1) {
        fprintf(stderr, "Event intent konflik/duplikat; queue ditahan.\n");
        errno = EEXIST;
        return -1;
    }
    if (count == 0) {
        if (sequence == (long long)id - 1 &&
            simpan_sequence(c, (long long)id) < 0)
            return -1;
        if (append_intent_record(c, record) < 0)
            return -1;
        count = 0;
        if (intent_record_count(c->event_file, record, id, &count) < 0 ||
            count != 1)
            return -1;
    } else if (sequence < (long long)id) {
        fprintf(stderr, "Sequence tertinggal dari event; audit manual.\n");
        errno = EINVAL;
        return -1;
    }

    if (unlink(c->intent_file) < 0 ||
        coinpulse_sync_parent(c->intent_file) < 0)
        return -1;
    fprintf(stderr, "Intent event %llu direkonsiliasi.\n", id);
    return 0;
}

static int recover_event_intent_startup(const Config *c)
{
    int lockfd = open(c->lock_file, O_CREAT | O_RDWR, 0600);
    int result;
    if (lockfd < 0)
        return -1;
    while (flock(lockfd, LOCK_EX) < 0) {
        if (errno == EINTR)
            continue;
        close(lockfd);
        return -1;
    }
    result = recover_event_intent_locked(c);
    if (flock(lockfd, LOCK_UN) < 0)
        result = -1;
    if (close(lockfd) < 0)
        result = -1;
    return result;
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

    if (recover_event_intent_locked(c) < 0 ||
        intent_path_state(c->intent_file) != 0 ||
        intent_path_state(c->intent_temp_file) != 0)
        goto gagal;
    if (baca_sequence(c, &id) != 0)
        goto gagal;

    if (id == LLONG_MAX) {
        fprintf(stderr, "Batas event ID tercapai\n");
        goto gagal;
    }

    id++;

    if (nominal <= 0 || pulsa <= 0) {
        fprintf(stderr, "Nominal/pulsa event tidak valid\\n");
        goto gagal;
    }
    long long event_time = (long long)time(NULL);
    if (event_time <= 0) {
        fprintf(stderr, "Waktu sistem tidak valid; event tidak dicatat\\n");
        goto gagal;
    }

    char event[256];
    int len = snprintf(event, sizeof(event),
        "{\"id\":%lld,\"time\":%lld,"
        "\"nominal\":%lld,\"pulsa\":%d}\n",
        id, event_time, nominal, pulsa);
    if (len < 0 || len >= (int)sizeof(event))
        goto gagal;

    /* Intent is durable before sequence reservation and event append. */
    if (create_event_intent_locked(c, event) < 0 ||
        simpan_sequence(c, id) != 0 ||
        append_intent_record(c, event) < 0)
        goto gagal;

    int verified = 0;
    if (intent_record_count(c->event_file, event,
                            (unsigned long long)id, &verified) < 0 ||
        intent_record_count(c->pending_file, event,
                            (unsigned long long)id, &verified) < 0 ||
        verified != 1)
        goto gagal;
    if (unlink(c->intent_file) < 0 ||
        coinpulse_sync_parent(c->intent_file) < 0)
        goto gagal;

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

    /*
     * JSON ini hanya cache status, tetapi file sementara tetap tidak boleh
     * mengikuti symlink atau menimpa file sisa dari proses sebelumnya.
     */
    int fd = open(temp, O_WRONLY | O_CREAT | O_EXCL, 0600);

    if (fd < 0) {
        perror("Gagal membuat JSON sementara");
        return;
    }

    FILE *f = fdopen(fd, "w");

    if (!f) {
        perror("Gagal membuka stream JSON");
        close(fd);
        unlink(temp);
        return;
    }

    tulis_json(f);

    if (fflush(f) != 0 || fsync(fileno(f)) != 0) {
        perror("Gagal menyimpan JSON");
        fclose(f);
        unlink(temp);
        return;
    }

    if (fclose(f) != 0) {
        perror("Gagal menutup JSON");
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

    if (recover_event_intent_startup(&cfg) < 0) {
        fprintf(stderr, "Startup dihentikan: intent event perlu pemulihan/audit.\n");
        return 1;
    }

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
    int serial_putus = 0;
    long long terakhir = 0;

    /* Finish debouncing any already-read pulses during orderly shutdown. */
    while (continue_pulse_loop(berjalan, pulsa)) {

        if (serial_putus && pulsa == 0)
            break;

        /* fd=-1 makes poll sleep for the debounce interval after disconnect. */
        pfd.fd = (serial_putus || !berjalan) ? -1 : fd;
        int hasil = poll(&pfd, 1, 50);

        if (hasil < 0) {
            if (errno == EINTR)
                continue;
            perror("poll");
            serial_putus = 1;
        }

        if (hasil > 0 && !serial_putus) {
            short events = pfd.revents;

            /* Drain readable bytes before treating combined POLLIN|POLLHUP as loss. */
            if (events & POLLIN) {
                unsigned char data;
                int read_result = read_serial_byte(fd, &data);

                if (read_result == 1) {
                    if (data == 0x00) {
                        pulsa++;
                        terakhir = waktu_ms();
                    }
                } else if (read_result == 0) {
                    fprintf(stderr, "Koneksi serial ditutup (EOF).\n");
                    serial_putus = 1;
                } else if (read_result < 0) {
                    perror("Gagal membaca serial");
                    serial_putus = 1;
                } else if (read_result == 3 &&
                           (events & (POLLERR | POLLHUP | POLLNVAL))) {
                    fprintf(stderr, "Koneksi serial terputus.\n");
                    serial_putus = 1;
                }
            } else if (events & (POLLERR | POLLHUP | POLLNVAL)) {
                fprintf(stderr, "Koneksi serial terputus.\n");
                serial_putus = 1;
            }
        }

        if (pulsa > 0 &&
            waktu_ms() - terakhir >= cfg.jeda_ms) {

            long long nominal = nominal_for_pulses(&cfg, pulsa);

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
                        "FATAL: gagal mencatat koin Rp%lld; pulsa tidak di-reset dan proses dihentikan untuk pemulihan.\n",
                        nominal);
                    close(fd);
                    return 1;
                }

            } else {

                fprintf(stderr,
                    "FATAL: jumlah pulsa tidak dikenal (%d); proses dihentikan untuk audit.\n",
                    pulsa);
                close(fd);
                return 1;
            }

            fflush(stdout);
            pulsa = 0;
        }
    }

    close(fd);

    printf("\nCoinPulse dihentikan.\n");

    return 0;
}
