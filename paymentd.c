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

#include "coinpulse_paths.h"

#ifndef SOCKET_FILE
#define SOCKET_FILE "/tmp/payment-control.sock"
#endif
#ifndef DAEMON_LOCK_FILE
#define DAEMON_LOCK_FILE "/var/run/paymentd.lock"
#endif
#define SOCKET_BUFFER 512

#define BUFFER_SIZE 512
#ifndef CONFIG_FILE
#define CONFIG_FILE "/etc/coinpulse/koin.conf"
#endif
#define MAX_DURATION 86400
#ifndef TX_LOW_BIN
#define TX_LOW_BIN     "/usr/bin/tx_low"
#endif
#ifndef TX_LOW_START
#define TX_LOW_START   TX_LOW_BIN " >/dev/null 2>&1 &"
#endif
#ifndef TX_LOW_RESTART
#define TX_LOW_RESTART TX_LOW_BIN " --restart >/dev/null 2>&1"
#endif
#ifndef TX_LOW_STOP
#define TX_LOW_STOP    TX_LOW_BIN " --stop >/dev/null 2>&1"
#endif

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

static int open_lock_file(const char *path);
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
);

static void serve_socket_once(int server_fd);
static int setup_socket(void);

static volatile sig_atomic_t running = 1;
static int coin_window_duration = 0;
static int ready_lock_fd = -1;

/* Acquired only after recovery and the control socket are both ready. */
static int acquire_ready_lock(void)
{
    int fd = open_lock_file(PAYMENTD_READY_LOCK_FILE);
    if (fd < 0)
        return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
        int saved_errno = errno;
        close(fd);
        errno = saved_errno;
        return -1;
    }
    return fd;
}


/*
 * Keep a process-wide singleton lock for the entire paymentd lifetime.
 * Acquire it before recovery or unlinking the control socket so a second
 * daemon cannot replace the socket of a live first instance.
 * Do not unlink the lock file: that could split flock ownership across inodes.
 */
static int acquire_daemon_lock(void)
{
    int fd = open_lock_file(DAEMON_LOCK_FILE);
    if (fd < 0)
        return -1;

    if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
        int saved_errno = errno;
        close(fd);
        errno = saved_errno;
        return -1;
    }

    return fd;
}

/* Event ID terakhir yang deadline TX_LOW-nya sudah direkonsiliasi. */
static unsigned long long tx_low_reconciled_event_id = 0;
static int tx_low_reconciled_valid = 0;

static int read_coin_window_duration(void)
{
    FILE *fp;
    char line[256];
    int found = 0;

    fp = fopen(CONFIG_FILE, "r");
    if (!fp)
        return -1;

    while (fgets(line, sizeof(line), fp)) {
        char *key = line;
        char *value;
        char *end;
        long number;
        size_t len;

        while (*key == ' ' || *key == '\t')
            key++;

        if (*key == '#' || *key == '\n' || *key == '\0')
            continue;

        value = strchr(key, '=');
        if (!value)
            continue;

        *value++ = '\0';

        end = key + strlen(key);
        while (end > key && (end[-1] == ' ' || end[-1] == '\t'))
            *--end = '\0';

        if (strcmp(key, "TX_LOW_DURATION") != 0)
            continue;

        while (*value == ' ' || *value == '\t')
            value++;

        len = strcspn(value, "\r\n#");
        value[len] = '\0';

        while (len > 0 && (value[len - 1] == ' ' || value[len - 1] == '\t'))
            value[--len] = '\0';

        errno = 0;
        number = strtol(value, &end, 10);

        if (errno != 0 || end == value || *end != '\0' ||
            number <= 0 || number > MAX_DURATION) {
            fclose(fp);
            return -1;
        }

        coin_window_duration = (int)number;
        found = 1;
        break;
    }

    if (ferror(fp)) {
        fclose(fp);
        return -1;
    }

    fclose(fp);
    return found ? 0 : -1;
}

static void handle_signal(int sig)
{
    (void)sig;
    running = 0;
}

/*
 * Do not use signal(): implementations may install SA_RESTART and leave
 * the blocking accept() asleep after SIGTERM. Without SA_RESTART, accept()
 * returns EINTR so main can reach the checked TX_LOW shutdown path.
 */
static int install_signal_handlers(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;

    if (sigaction(SIGINT, &sa, NULL) < 0 ||
        sigaction(SIGTERM, &sa, NULL) < 0)
        return -1;

    return signal(SIGPIPE, SIG_IGN) == SIG_ERR ? -1 : 0;
}

static int state_guard_is_open(void)
{
    char value[8];
    struct stat st;
    int fd = open(STATE_GUARD_FILE, O_RDONLY | O_NOFOLLOW);
    if (fd < 0)
        return 0;
    if (flock(fd, LOCK_SH) < 0) {
        close(fd);
        return 0;
    }
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size != 8 ||
        pread(fd, value, sizeof(value), 0) != (ssize_t)sizeof(value)) {
        flock(fd, LOCK_UN);
        close(fd);
        return 0;
    }
    flock(fd, LOCK_UN);
    close(fd);
    return memcmp(value, "OPEN____", 8) == 0;
}

static int tx_low_control(const char *command)
{
    int starts_worker =
        strcmp(command, TX_LOW_START) == 0 ||
        strcmp(command, TX_LOW_RESTART) == 0 ||
        strstr(command, "--start-for") != NULL;

    if (starts_worker && !state_guard_is_open()) {
        fprintf(stderr, "TX_LOW: aktivasi ditolak; payment state guard tidak OPEN.\n");
        errno = EROFS;
        return -1;
    }

    int result = system(command);

    if (result == -1) {
        perror("TX_LOW: gagal menjalankan perintah");
        return -1;
    }

    if (result != 0) {
        fprintf(stderr,
                "TX_LOW: perintah gagal, status=%d\n",
                result);
        return -1;
    }

    return 0;
}
/*
 * STOP yang gagal tidak boleh dianggap sebagai penghentian aman.
 * Catat konteksnya agar kegagalan worker TX_LOW mudah ditelusuri.
 */
static int tx_low_stop_checked(const char *context)
{
    if (tx_low_control(TX_LOW_STOP) < 0) {
        fprintf(stderr,
                "CRITICAL: TX_LOW STOP gagal pada %s; "
                "periksa kondisi TXD dan worker secara manual.\n",
                context);
        return -1;
    }
    return 0;
}

static int tx_low_wait_ready(void)
{
    int attempt;

    for (attempt = 0; attempt < 20; attempt++) {
        int result = system(TX_LOW_BIN " --status >/dev/null 2>&1");

        if (result == 0)
            return 0;

        usleep(100000);
    }

    fprintf(stderr, "TX_LOW: READY tidak tercapai dalam 2 detik.\n");
    return -1;
}

/* Pulihkan TX_LOW hanya selama sisa coin window yang tersimpan. */
static int tx_low_start_for_deadline(long long deadline)
{
    long long now = (long long)time(NULL);
    long long remaining;
    char command[128];
    int len;

    if (now <= 0)
        return -1;
    if (deadline <= now)
        return 0;

    remaining = deadline - now;
    if (remaining > MAX_DURATION)
        return -1;

    len = snprintf(command, sizeof(command),
                   TX_LOW_BIN " --start-for %lld >/dev/null 2>&1 &",
                   remaining);
    if (len < 0 || (size_t)len >= sizeof(command))
        return -1;
    if (tx_low_control(command) < 0)
        return -1;

    return tx_low_wait_ready();
}

static int tx_low_restart_or_recover(void)
{
    if (tx_low_control(TX_LOW_RESTART) == 0) {
        if (tx_low_wait_ready() == 0)
            return 0;

        fprintf(stderr,
                "TX_LOW: RESTART belum mencapai READY. Pemulihan dimulai.\n");
    } else {
        fprintf(stderr,
                "TX_LOW: RESTART gagal. Pemulihan dimulai.\n");
    }

    if (tx_low_control(TX_LOW_STOP) < 0) {
        fprintf(stderr,
                "TX_LOW: STOP gagal. START ulang dibatalkan.\n");
        return -1;
    }

    if (tx_low_control(TX_LOW_START) < 0) {
        fprintf(stderr,
                "TX_LOW: START ulang gagal.\n");
        return -1;
    }

    if (tx_low_wait_ready() < 0) {
        fprintf(stderr,
                "TX_LOW: READY gagal setelah pemulihan.\n");
        tx_low_stop_checked("pemulihan setelah READY gagal");
        return -1;
    }

    return 0;
}

/* Open persistent lock paths without following symlinks or accepting special files. */
static int open_lock_file(const char *path)
{
    int fd = open(path, O_RDWR | O_CREAT | O_NOFOLLOW, 0600);
    struct stat st;

    if (fd < 0)
        return -1;
    if (fstat(fd, &st) < 0) {
        int saved_errno = errno;
        close(fd);
        errno = saved_errno;
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        errno = EINVAL;
        return -1;
    }
    return fd;
}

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

static int save_state_file(const PaymentState *s)
{
    char temp[160];
    char data[384];

    /*
     * Pastikan string IP dan MAC memiliki terminator.
     */
    if (memchr(s->owner_ip, '\0', sizeof(s->owner_ip)) == NULL ||
        memchr(s->owner_mac, '\0', sizeof(s->owner_mac)) == NULL)
        return -1;

    /*
     * Validasi pasangan IP dan MAC.
     */
    if (strcmp(s->owner_ip, "-") == 0) {
        if (strcmp(s->owner_mac, "-") != 0)
            return -1;
    } else {
        struct in_addr addr;

        if (inet_pton(AF_INET, s->owner_ip, &addr) != 1 ||
            !valid_mac(s->owner_mac))
            return -1;
    }

    if ((s->active != 0 && s->active != 1) ||
        s->balance < 0 || s->balance % 500 != 0 ||
        s->started_at < 0 ||
        s->expires_at < 0 ||
        s->coin_deadline < 0 ||
        s->committed < 0 ||
        s->committed > 2 ||
        s->paid_amount < 0 ||
        s->committed_at < 0)
        return -1;
        
    snprintf(temp, sizeof(temp), "%s.tmp", STATE_FILE);

    int len = snprintf(
        data, sizeof(data),
        "{\"active\":%d,\"balance\":%lld,"
        "\"last_event_id\":%llu,"
        "\"started_at\":%lld,\"expires_at\":%lld,"
        "\"coin_deadline\":%lld,"
        "\"owner_ip\":\"%s\",\"owner_mac\":\"%s\","
        "\"committed\":%d,\"paid_amount\":%lld,"
        "\"committed_at\":%lld}\n",
        s->active,
        s->balance,
        s->last_event_id,
        s->started_at,
        s->expires_at,
        s->coin_deadline,
        s->owner_ip,
        s->owner_mac,
        s->committed,
        s->paid_amount,
        s->committed_at
    );

    if (len < 0 || (size_t)len >= sizeof(data))
        return -1;

    /* Refuse stale files and symlinks; never truncate an unexpected path. */
    int fd = open(temp, O_WRONLY | O_CREAT | O_EXCL, 0600);

    if (fd < 0)
        return -1;

    int result = write_all(fd, data, (size_t)len);

    if (result == 0 && fsync(fd) < 0)
        result = -1;

    if (close(fd) < 0 && result == 0)
        result = -1;

    if (result < 0) {
        unlink(temp);
        return -1;
    }

    if (rename(temp, STATE_FILE) < 0) {
        unlink(temp);
        return -1;
    }

    if (coinpulse_sync_parent(STATE_FILE) < 0)
        return -2; /* Rename succeeded; directory durability is uncertain. */

    return 0;
}


/* Persistent fail-closed guard around every payment-state replacement. */
static int state_guard_write_locked(int fd, const char *value)
{
    struct stat st;
    size_t offset = 0;

    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size != 8)
        return -1;

    while (offset < 8) {
        ssize_t n = pwrite(fd, value + offset, 8 - offset, (off_t)offset);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        offset += (size_t)n;
    }
    return fsync(fd);
}

/*
 * A crash after creating STATE_FILE.tmp but before rename leaves a stale
 * regular file. Do not follow symlinks or remove unexpected object types.
 * Return 0 when absent, 1 when it is a regular file, and -1 otherwise.
 */
static int state_temp_status(char *temp, size_t temp_size)
{
    struct stat st;

    if (snprintf(temp, temp_size, "%s.tmp", STATE_FILE) >=
        (int)temp_size) {
        errno = ENAMETOOLONG;
        return -1;
    }

    if (lstat(temp, &st) < 0)
        return errno == ENOENT ? 0 : -1;

    if (!S_ISREG(st.st_mode)) {
        errno = EINVAL;
        return -1;
    }

    return 1;
}

static int state_temp_remove_durably(const char *temp)
{
    if (unlink(temp) < 0)
        return -1;

    /* Do not reopen the guard until the stale name is durably removed. */
    return coinpulse_sync_parent(temp);
}

static int state_guard_reconcile_locked(int fd)
{
    char value[8];
    char temp[512];
    struct stat st;
    int temp_status;

    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size != 8 ||
        pread(fd, value, sizeof(value), 0) != (ssize_t)sizeof(value))
        return -1;

    if (memcmp(value, "OPEN____", 8) == 0) {
        temp_status = state_temp_status(temp, sizeof(temp));
        if (temp_status == 0)
            return 0;

        /*
         * Any unexpected temp object or stale regular temp means state
         * persistence cannot safely proceed. Close activation first.
         */
        if (state_guard_write_locked(fd, "BLOCKED_") < 0)
            return -1;
        if (temp_status < 0)
            return -1;
    } else if (memcmp(value, "BLOCKED_", 8) != 0) {
        return -1;
    }

    /*
     * BLOCKED may mean a crash before or after rename; first make the
     * current state-file namespace durable, then reconcile any pre-rename
     * temporary file left by the interrupted writer.
     */
    if (coinpulse_sync_parent(STATE_FILE) < 0)
        return -1;

    temp_status = state_temp_status(temp, sizeof(temp));
    if (temp_status < 0)
        return -1;
    if (temp_status > 0 && state_temp_remove_durably(temp) < 0)
        return -1;

    return state_guard_write_locked(fd, "OPEN____");
}

static int state_guard_reconcile(void)
{
    int fd = open(STATE_GUARD_FILE, O_RDWR | O_NOFOLLOW);
    int result;

    if (fd < 0) {
        tx_low_stop_checked("payment state guard tidak tersedia");
        return -1;
    }
    if (flock(fd, LOCK_EX) < 0) {
        close(fd);
        tx_low_stop_checked("payment state guard gagal dikunci");
        return -1;
    }
    result = state_guard_reconcile_locked(fd);
    flock(fd, LOCK_UN);
    close(fd);
    if (result < 0)
        tx_low_stop_checked("payment state guard gagal direkonsiliasi");
    return result;
}

static int save_state(const PaymentState *s)
{
    int fd = open(STATE_GUARD_FILE, O_RDWR | O_NOFOLLOW);
    int result;

    if (fd < 0) {
        tx_low_stop_checked("payment state guard tidak tersedia saat menyimpan state");
        return -1;
    }
    if (flock(fd, LOCK_EX) < 0) {
        close(fd);
        tx_low_stop_checked("payment state guard gagal dikunci saat menyimpan state");
        return -1;
    }

    if (state_guard_reconcile_locked(fd) < 0) {
        result = -1;
        tx_low_stop_checked("payment state temp tidak aman untuk dipulihkan");
        goto out;
    }

    /* The guard must be durable before save_state_file can rename state. */
    if (state_guard_write_locked(fd, "BLOCKED_") < 0) {
        result = -1;
        tx_low_stop_checked("payment state guard gagal dikunci");
        goto out;
    }

    result = save_state_file(s);
    if (result == -2) {
        tx_low_stop_checked("payment state sync tidak pasti");
        goto out;
    }

    /* -1 is guaranteed pre-rename, so the previous state is still intact. */
    if (state_guard_write_locked(fd, "OPEN____") < 0) {
        result = -2;
        tx_low_stop_checked("payment state guard gagal dibuka kembali");
        goto out;
    }

out:
    flock(fd, LOCK_UN);
    close(fd);
    return result;
}


static int expect_text(const char **p, const char *text)
{
    size_t len = strlen(text);

    if (strncmp(*p, text, len) != 0)
        return -1;

    *p += len;
    return 0;
}


static int parse_state_uint(
    const char **p,
    unsigned long long *value
)
{
    char *end;

    if (**p < '0' || **p > '9')
        return -1;

    errno = 0;

    unsigned long long result = strtoull(*p, &end, 10);

    if (errno == ERANGE || end == *p)
        return -1;

    *value = result;
    *p = end;

    return 0;
}


static int parse_state_ll(
    const char **p,
    long long *value
)
{
    unsigned long long result;

    if (parse_state_uint(p, &result) < 0)
        return -1;

    if (result > LLONG_MAX)
        return -1;

    *value = (long long)result;

    return 0;
}


static int parse_state_int(
    const char **p,
    int *value
)
{
    unsigned long long result;

    if (parse_state_uint(p, &result) < 0)
        return -1;

    if (result > INT_MAX)
        return -1;

    *value = (int)result;

    return 0;
}


static int parse_state_string(
    const char **p,
    char *output,
    size_t output_size
)
{
    if (**p != '"')
        return -1;

    (*p)++;

    size_t i = 0;

    while (**p != '\0' && **p != '"') {
        unsigned char c = (unsigned char)**p;

        /* String hanya menerima karakter sederhana. */
        if (c < 0x20 || c == '\\')
            return -1;

        if (i + 1 >= output_size)
            return -1;

        output[i++] = **p;
        (*p)++;
    }

    if (**p != '"')
        return -1;

    (*p)++;

    output[i] = '\0';

    return 0;
}


static int parse_state_line(
    const char *line,
    PaymentState *s,
    int fields
)
{
    const char *p = line;

    memset(s, 0, sizeof(*s));

    snprintf(s->owner_ip, sizeof(s->owner_ip), "-");
    snprintf(s->owner_mac, sizeof(s->owner_mac), "-");

    if (expect_text(&p, "{\"active\":") < 0 ||
        parse_state_int(&p, &s->active) < 0 ||
        expect_text(&p, ",\"balance\":") < 0 ||
        parse_state_ll(&p, &s->balance) < 0 ||
        expect_text(&p, ",\"last_event_id\":") < 0 ||
        parse_state_uint(&p, &s->last_event_id) < 0 ||
        expect_text(&p, ",\"started_at\":") < 0 ||
        parse_state_ll(&p, &s->started_at) < 0 ||
        expect_text(&p, ",\"expires_at\":") < 0 ||
        parse_state_ll(&p, &s->expires_at) < 0)
        return -1;

    if (fields >= 8) {
        if (expect_text(&p, ",\"coin_deadline\":") < 0 ||
            parse_state_ll(&p, &s->coin_deadline) < 0 ||
            expect_text(&p, ",\"owner_ip\":") < 0 ||
            parse_state_string(
                &p, s->owner_ip, sizeof(s->owner_ip)
            ) < 0 ||
            expect_text(&p, ",\"owner_mac\":") < 0 ||
            parse_state_string(
                &p, s->owner_mac, sizeof(s->owner_mac)
            ) < 0)
            return -1;
    }

    if (fields == 11) {
        if (expect_text(&p, ",\"committed\":") < 0 ||
            parse_state_int(&p, &s->committed) < 0 ||
            expect_text(&p, ",\"paid_amount\":") < 0 ||
            parse_state_ll(&p, &s->paid_amount) < 0 ||
            expect_text(&p, ",\"committed_at\":") < 0 ||
            parse_state_ll(&p, &s->committed_at) < 0)
            return -1;
    }

    if (expect_text(&p, "}") < 0)
        return -1;

    while (*p == ' ' || *p == '\t' ||
           *p == '\r' || *p == '\n')
        p++;

    if (*p != '\0')
        return -1;

    return 0;
}



static int load_state(PaymentState *s)
{
int state_fd = open(STATE_FILE, O_RDONLY | O_NOFOLLOW);
if (state_fd < 0) {
    if (errno == ENOENT)
        fprintf(stderr,
                "Payment state tidak ditemukan; provisioning eksplisit diperlukan.\n");
    return -1;
}

struct stat state_st;
if (fstat(state_fd, &state_st) < 0) {
    int saved_errno = errno;
    close(state_fd);
    errno = saved_errno;
    return -1;
}
if (!S_ISREG(state_st.st_mode)) {
    close(state_fd);
    errno = EINVAL;
    return -1;
}

FILE *fp = fdopen(state_fd, "r");
if (!fp) {
    close(state_fd);
    return -1;
}

char line[512];  

if (!fgets(line, sizeof(line), fp)) {  
    fclose(fp);  
    return -1;  
}  

/* Tolak file yang terlalu panjang atau memiliki baris tambahan. */  
if (!strchr(line, '\n') && !feof(fp)) {  
    fclose(fp);  
    return -1;  
}  

int extra = fgetc(fp);  

if (extra != EOF || ferror(fp)) {  
    fclose(fp);  
    return -1;  
}  

fclose(fp);  


int count = 0;  
int migrate = 0;  

/*  
 * Coba format terbaru: 11 field.  
 */  
if (parse_state_line(line, s, 11) == 0) {  
    count = 11;  
} else if (parse_state_line(line, s, 8) == 0) {  
    /*  
     * Format sebelumnya: 8 field.  
     */  
    count = 8;  
    migrate = 1;  
} else if (parse_state_line(line, s, 5) == 0) {  
    /*  
     * Format lama: 5 field.  
     */  
    count = 5;  
    migrate = 1;  
    s->coin_deadline = 0;  
} else {  
    fprintf(stderr, "Format payment state tidak valid.\n");  
    return -1;  
}  

/* Validasi nilai state. */  
if ((s->active != 0 && s->active != 1) ||  
    s->balance < 0 || s->balance % 500 != 0 ||  
    s->started_at < 0 ||  
    s->expires_at < 0 ||  
    s->coin_deadline < 0 ||  
    s->committed < 0 ||  
    s->committed > 2 ||  
    s->paid_amount < 0 ||  
    s->committed_at < 0)  
    return -1;  

/*  
 * Validasi konsistensi transaksi.  
 */  

if (s->committed == 0) {  
    if (s->paid_amount != 0 ||  
        s->committed_at != 0)  
        return -1;  
}  

if (s->committed == 1 || s->committed == 2) {  
    if (s->active != 0 ||  
        s->balance != 0 ||  
        s->paid_amount <= 0 ||  
        s->paid_amount % 500 != 0 ||  
        s->committed_at <= 0)  
        return -1;  

    long long units = s->paid_amount / 500;  

    if (units > LLONG_MAX / 1800)  
        return -1;  

    long long duration = units * 1800;  

    if (s->committed_at > LLONG_MAX - duration)  
        return -1;  

    if (s->expires_at != s->committed_at + duration)  
        return -1;  
}  

/* Validasi identitas pemilik sesi. */  
if (strcmp(s->owner_ip, "-") != 0) {  
    struct in_addr addr;  

    if (inet_pton(AF_INET, s->owner_ip, &addr) != 1 ||  
        !valid_mac(s->owner_mac))  
        return -1;  

} else if (strcmp(s->owner_mac, "-") != 0) {  
    return -1;  
}  

/*  
 * Tolak migrasi jika sesi lama masih aktif  
 * dan formatnya belum memiliki identitas pemilik.  
 */  
if (migrate && count == 5 && s->active == 1) {  
    fprintf(stderr,  
            "State lama memiliki active=1. "  
            "Migrasi ditolak; periksa state secara manual.\n");  
    return -1;  
}  

/* Simpan ulang state lama dalam format 11 field. */  
if (migrate)  
    return save_state(s);  

return 0;

}

static int parse_unsigned(
    const char **p,
    unsigned long long *value
)
{
    char *end;

    if (**p < '0' || **p > '9')
        return -1;

    errno = 0;
    unsigned long long result = strtoull(*p, &end, 10);

    if (errno == ERANGE || end == *p)
        return -1;

    *value = result;
    *p = end;

    return 0;
}


static int parse_signed(
    const char **p,
    long long *value
)
{
    char *end;

    if (**p < '0' || **p > '9')
        return -1;

    errno = 0;
    long long result = strtoll(*p, &end, 10);

    if (errno == ERANGE || end == *p)
        return -1;

    *value = result;
    *p = end;

    return 0;
}

static int parse_event(
    const char *line,
    unsigned long long *id,
    long long *timestamp,
    long long *nominal,
    int *pulses
)
{
    const char *p = line;
    unsigned long long event_id;
    long long event_time;
    long long event_nominal;
    long long event_pulses;

    if (strncmp(p, "{\"id\":", 6) != 0)
        return -1;

    p += 6;

    if (parse_unsigned(&p, &event_id) < 0)
        return -1;

    if (strncmp(p, ",\"time\":", 8) != 0)
        return -1;

    p += 8;

    if (parse_signed(&p, &event_time) < 0)
        return -1;

    if (strncmp(p, ",\"nominal\":", 11) != 0)
        return -1;

    p += 11;

    if (parse_signed(&p, &event_nominal) < 0)
        return -1;

    if (strncmp(p, ",\"pulsa\":", 9) != 0)
        return -1;

    p += 9;

    if (parse_signed(&p, &event_pulses) < 0)
        return -1;

    if (*p++ != '}')
        return -1;

    while (*p == ' ' || *p == '\t' ||
           *p == '\r' || *p == '\n')
        p++;

    if (*p != '\0')
        return -1;

    if (event_id == 0 ||
        event_time <= 0 ||
        event_nominal <= 0 ||
        event_pulses <= 0 ||
        event_pulses > INT_MAX)
        return -1;

    *id = event_id;
    *timestamp = event_time;
    *nominal = event_nominal;
    *pulses = (int)event_pulses;

    return 0;
}

/*
 * Event sequence tidak boleh lebih kecil dari last_event_id yang sudah
 * tersimpan. Jika lebih kecil, file sequence mungkin dipulihkan dari backup
 * lama dan ID baru dapat bertabrakan dengan event yang sudah dikreditkan.
 * Pemanggil memegang event lock dan state lock.
 */
static int validate_sequence_floor(unsigned long long last_event_id,
                                   unsigned long long *sequence_out)
{
    int sequence_fd = open(SEQ_FILE, O_RDONLY | O_NOFOLLOW);
    char line[64];
    char *end;
    unsigned long long sequence;
    struct stat sequence_st;

    if (sequence_fd < 0) {
        fprintf(stderr, "Event sequence tidak tersedia; antrean ditahan.\n");
        return -1;
    }
    if (fstat(sequence_fd, &sequence_st) < 0) {
        int saved_errno = errno;
        close(sequence_fd);
        errno = saved_errno;
        return -1;
    }
    if (!S_ISREG(sequence_st.st_mode)) {
        close(sequence_fd);
        errno = EINVAL;
        fprintf(stderr, "Event sequence bukan regular file; antrean ditahan.\n");
        return -1;
    }
    FILE *fp = fdopen(sequence_fd, "r");
    if (!fp) {
        close(sequence_fd);
        return -1;
    }

    if (!fgets(line, sizeof(line), fp) ||
        (!strchr(line, '\n') && !feof(fp))) {
        fclose(fp);
        fprintf(stderr, "Event sequence kosong atau terlalu panjang; antrean ditahan.\n");
        return -1;
    }

    /*
     * koin.c always writes one canonical decimal line terminated by newline.
     * Reject signs, leading/trailing whitespace, extra records and missing
     * newline so damaged sequence files fail closed.
     */
    if (line[0] < '0' || line[0] > '9') {
        fclose(fp);
        fprintf(stderr, "Event sequence tidak valid; antrean ditahan.\n");
        return -1;
    }

    errno = 0;
    sequence = strtoull(line, &end, 10);
    if (errno == ERANGE || end == line || *end != '\n' || end[1] != '\0') {
        fclose(fp);
        fprintf(stderr, "Event sequence harus satu baris angka kanonik; antrean ditahan.\n");
        return -1;
    }

    int ch = fgetc(fp);
    if (ch != EOF || ferror(fp)) {
        fclose(fp);
        fprintf(stderr, "Event sequence memiliki data tambahan atau gagal dibaca; antrean ditahan.\n");
        return -1;
    }
    fclose(fp);

    if (sequence_out)
        *sequence_out = sequence;

    if (sequence < last_event_id) {
        fprintf(stderr,
                "Event sequence (%llu) lebih kecil dari last_event_id (%llu); "
                "antrean ditahan untuk audit.\n",
                sequence, last_event_id);
        return -1;
    }

    return 0;
}


/*
 * Rotasi antrean ketika LOCK_FILE sudah dikunci
 * oleh pemanggil.
 */
static int rotate_queue_locked(void)
{
    int fd;
    struct stat st;

    /* Pending lama harus berupa regular file; jangan ikuti symlink. */
    if (lstat(PENDING_FILE, &st) == 0) {
        if (!S_ISREG(st.st_mode)) {
            errno = EINVAL;
            return -1;
        }
        return 0;
    }
    if (errno != ENOENT)
        return -1;

    /* Pastikan file event tersedia dan merupakan regular file. */
    fd = open(EVENT_FILE,
              O_CREAT | O_WRONLY | O_APPEND | O_NOFOLLOW, 0600);
    if (fd < 0)
        return -1;

    if (fstat(fd, &st) < 0) {
        int saved_errno = errno;
        close(fd);
        errno = saved_errno;
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        errno = EINVAL;
        return -1;
    }
    if (close(fd) < 0)
        return -1;

    /* Tidak ada event untuk dipindahkan. */
    if (st.st_size == 0)
        return 0;

    /* Pindahkan antrean event menjadi pending. */
    if (rename(EVENT_FILE, PENDING_FILE) < 0)
        return -1;

    if (coinpulse_sync_parent(PENDING_FILE) < 0)
        return -1;

    /*
     * Buat file event baru.
     * Pending tetap dipertahankan jika gagal.
     */
    fd = open(EVENT_FILE,
              O_CREAT | O_WRONLY | O_APPEND | O_NOFOLLOW, 0600);
    if (fd < 0)
        return -1;

    if (fstat(fd, &st) < 0) {
        int saved_errno = errno;
        close(fd);
        errno = saved_errno;
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        errno = EINVAL;
        return -1;
    }
    if (close(fd) < 0)
        return -1;

    if (coinpulse_sync_parent(EVENT_FILE) < 0)
        return -1;

    return 1;
}


/*
 * Flush antrean dari loop utama dengan event lock.
 * flush_event_queue() dan process_pending() hanya boleh berjalan
 * ketika pemanggil memegang LOCK_FILE.
 */
static int rotate_queue(void)
{
    int lockfd = open_lock_file(LOCK_FILE);

    if (lockfd < 0)
        return -1;

    while (flock(lockfd, LOCK_EX) < 0) {
        if (errno == EINTR)
            continue;

        close(lockfd);
        return -1;
    }

    int result = flush_event_queue();

    if (flock(lockfd, LOCK_UN) < 0)
        result = -1;

    if (close(lockfd) < 0)
        result = -1;

    return result;
}

/*
 * Tahap A:
 * Belum ada sesi pembayaran aktif.
 * Event dicatat sebagai sudah diamati, tetapi tidak
 * dikreditkan ke saldo siapa pun.
 */

static int lock_payment_state(void)
{
    int fd = open_lock_file(STATE_LOCK_FILE);

    if (fd < 0)
        return -1;

    while (flock(fd, LOCK_EX) < 0) {
        if (errno == EINTR)
            continue;

        close(fd);
        return -1;
    }

    return fd;
}


static void unlock_payment_state(int fd)
{
    if (fd >= 0) {
        flock(fd, LOCK_UN);
        close(fd);
    }
}


/*
 * Preflight the complete, well-formed pending queue before applying any
 * state changes. Event IDs may have gaps (a sequence reservation can fail
 * before append), but they must be strictly increasing in file order.
 *
 * Return 1 for a fully valid ordered queue, 0 when the existing processor
 * should handle a malformed/partial record, and -1 for I/O or ordering
 * failure. Always rewind the stream before returning.
 */
static int validate_pending_order(FILE *fp, unsigned long long sequence)
{
    char line[BUFFER_SIZE];
    unsigned long long previous_id = 0;
    int have_previous = 0;
    int result = 1;

    if (fseek(fp, 0, SEEK_SET) < 0)
        return -1;
    clearerr(fp);

    while (fgets(line, sizeof(line), fp)) {
        unsigned long long id;
        long long timestamp, nominal;
        int pulses;

        if (!strchr(line, '\n') && !feof(fp)) {
            result = 0;
            break;
        }

        if (parse_event(line, &id, &timestamp, &nominal, &pulses) < 0) {
            result = 0;
            break;
        }

        (void)timestamp;
        (void)nominal;
        (void)pulses;

        if (id > sequence) {
            fprintf(stderr,
                    "Pending event ID %llu melebihi sequence tersimpan %llu. "
                    "Pending ditahan tanpa perubahan saldo.\n",
                    id, sequence);
            result = -1;
            break;
        }

        if (have_previous && id <= previous_id) {
            fprintf(stderr,
                    "Urutan event ID tidak valid: %llu setelah %llu. "
                    "Pending ditahan tanpa perubahan saldo.\n",
                    id, previous_id);
            result = -1;
            break;
        }

        previous_id = id;
        have_previous = 1;
    }

    if (ferror(fp))
        result = -1;

    clearerr(fp);
    if (fseek(fp, 0, SEEK_SET) < 0)
        return -1;

    return result;
}

static int process_pending(void)
{
    /* Reconcile an interrupted prior save before replay or worker activation. */
    if (state_guard_reconcile() < 0)
        return -1;

    int pending_fd = open(PENDING_FILE, O_RDWR | O_NOFOLLOW);
    if (pending_fd < 0)
        return errno == ENOENT ? 0 : -1;

    struct stat pending_st;
    if (fstat(pending_fd, &pending_st) < 0) {
        int saved_errno = errno;
        close(pending_fd);
        errno = saved_errno;
        return -1;
    }
    if (!S_ISREG(pending_st.st_mode)) {
        close(pending_fd);
        errno = EINVAL;
        fprintf(stderr, "Pending bukan regular file; queue ditahan.\n");
        return -1;
    }

    FILE *fp = fdopen(pending_fd, "r+");
    if (!fp) {
        close(pending_fd);
        return -1;
    }

    int lockfd = lock_payment_state();

    if (lockfd < 0) {
        fclose(fp);
        fprintf(stderr, "Gagal mengunci state pembayaran!\n");
        return -1;
    }

    PaymentState state;

    if (load_state(&state) < 0) {
        fprintf(stderr, "Gagal membaca state pembayaran!\n");
        fclose(fp);
        unlock_payment_state(lockfd);
        return -1;
    }

    unsigned long long sequence = 0;
    if (validate_sequence_floor(state.last_event_id, &sequence) < 0) {
        fclose(fp);
        unlock_payment_state(lockfd);
        return -1;
    }

    char line[BUFFER_SIZE];

    unsigned long long id;
    long long timestamp, nominal;
    int pulses;

    int result = 0;
    int order_check = validate_pending_order(fp, sequence);

    if (order_check < 0) {
        fprintf(stderr,
                "Pending event order check failed; queue retained.\n");
        result = -1;
    }

    while (result == 0) {
        long line_start = ftell(fp);

        if (line_start < 0) {
            fprintf(stderr, "Gagal membaca posisi pending!\n");
            result = -1;
            break;
        }

        if (!fgets(line, sizeof(line), fp))
            break;

        int has_newline = strchr(line, '\n') != NULL;

        /*
         * Baris memenuhi buffer tetapi belum mencapai newline
         * dan belum EOF: kemungkinan event terlalu panjang.
         * Jangan dipotong atau dikarantina.
         */
        if (!has_newline && !feof(fp)) {
            fprintf(stderr, "Event terlalu panjang!\n");
            result = -1;
            break;
        }

        /*
         * Validasi event.
         */
        if (parse_event(
                line,
                &id,
                &timestamp,
                &nominal,
                &pulses
            ) < 0) {

            /*
             * Hanya baris terakhir tanpa newline yang gagal
             * diparse yang boleh masuk karantina.
             */
            if (!has_newline && feof(fp)) {
                size_t tail_len = strlen(line);

                int badfd = open(
                    BAD_FILE,
                    O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW,
                    0600
                );

                if (badfd < 0) {
                    perror("Membuka file karantina");
                    result = -1;
                    break;
                }

                struct stat bad_st;
                if (fstat(badfd, &bad_st) < 0) {
                    int saved_errno = errno;
                    close(badfd);
                    errno = saved_errno;
                    result = -1;
                    break;
                }
                if (!S_ISREG(bad_st.st_mode)) {
                    close(badfd);
                    errno = EINVAL;
                    fprintf(stderr, "File karantina bukan regular file; pending ditahan.\n");
                    result = -1;
                    break;
                }

                int bad_result = write_all(
                    badfd,
                    line,
                    tail_len
                );

                if (bad_result == 0)
                    bad_result = write_all(badfd, "\n", 1);

                if (bad_result == 0 && fsync(badfd) < 0)
                    bad_result = -1;

                if (close(badfd) < 0)
                    bad_result = -1;

                if (bad_result == 0 &&
                    coinpulse_sync_parent(BAD_FILE) < 0)
                    bad_result = -1;

                if (bad_result < 0) {
                    perror("Menyimpan event karantina");
                    result = -1;
                    break;
                }

                /*
                 * Kembali ke awal baris yang rusak,
                 * lalu buang bagian tersebut dari pending.
                 */
                if (fseek(fp, line_start, SEEK_SET) < 0) {
                    perror("Mengatur posisi pending");
                    result = -1;
                    break;
                }

                if (ftruncate(fileno(fp), (off_t)line_start) < 0) {
                    perror("Memotong pending");
                    result = -1;
                    break;
                }

                if (fsync(fileno(fp)) < 0) {
                    perror("Menyimpan perubahan pending");
                    result = -1;
                    break;
                }

                printf(
                    "Event terakhir tidak lengkap dipindahkan ke %s\n",
                    BAD_FILE
                );

                break;
            }

            /*
             * Baris yang sudah memiliki newline tetapi rusak
             * bukan dianggap potongan append. Pending ditahan
             * agar tidak ada event yang diam-diam dibuang.
             */
            fprintf(stderr, "Format event tidak valid!\n");
            result = -1;
            break;
        }

        (void)pulses;

        /*
         * Event yang sudah pernah diproses tidak dikreditkan lagi.
         */
        if (id <= state.last_event_id)
            continue;

        int credited = 0;
        long long now = (long long)time(NULL);

        if (state.active &&
            state.committed == 0 &&
            timestamp >= state.started_at &&
            timestamp <= state.coin_deadline &&
            timestamp <= now &&
            nominal >= 500 &&
            nominal % 500 == 0 &&
            state.balance <= LLONG_MAX - nominal &&
            timestamp <= LLONG_MAX - coin_window_duration) {

            state.balance += nominal;

            long long new_deadline = timestamp + coin_window_duration;

            if (new_deadline > state.coin_deadline)
                state.coin_deadline = new_deadline;

            credited = 1;
        }

        /*
         * ID tetap dicatat meskipun event tidak memenuhi
         * syarat untuk dikreditkan.
         */
        state.last_event_id = id;

        if (save_state(&state) < 0) {
            fprintf(stderr, "Gagal menyimpan state!\n");
            result = -1;
            break;
        }

        if (credited) {
            printf(
                "Event %llu dikreditkan: Rp%lld, saldo Rp%lld\n",
                id,
                nominal,
                state.balance
            );
        } else {
            printf(
                "Event %llu diabaikan: Rp%lld\n",
                id,
                nominal
            );
        }

        fflush(stdout);
    }

    if (ferror(fp))
        result = -1;

    if (fclose(fp) != 0) {
        perror("Menutup pending");
        result = -1;
    }

    unlock_payment_state(lockfd);

    /*
     * Rekonsiliasi TX_LOW hanya sekali untuk setiap last_event_id.
     * Jika unlink pending gagal setelah rekonsiliasi sukses, retry
     * tidak akan mematikan/menyalakan worker berulang kali.
     *
     * Jika worker hilang, status READY tetap memaksa recovery.
     */
    if (result == 0) {
        if (state.active == 1 &&
            state.committed == 0 &&
            state.coin_deadline > (long long)time(NULL)) {

            int worker_ready =
                (system(TX_LOW_BIN " --status >/dev/null 2>&1") == 0);

            if (!tx_low_reconciled_valid ||
                tx_low_reconciled_event_id != state.last_event_id ||
                !worker_ready) {

                if (tx_low_stop_checked(
                        "sinkronisasi deadline event koin") < 0) {
                    result = -1;
                } else if (tx_low_start_for_deadline(
                               state.coin_deadline) < 0) {
                    fprintf(stderr,
                            "Event: TX_LOW gagal diselaraskan dengan deadline; pending dipertahankan per retry.\n");
                    tx_low_stop_checked(
                        "retry sinkronisasi deadline event koin");
                    result = -1;
                }
            }
        }

        if (result == 0) {
            tx_low_reconciled_event_id = state.last_event_id;
            tx_low_reconciled_valid = 1;
        }
    }

    /*
     * Pending baru dihapus setelah event aman diproses dan
     * rekonsiliasi TX_LOW berhasil. last_event_id mencegah kredit ganda.
     */
    if (result == 0) {
        if (unlink(PENDING_FILE) < 0 && errno != ENOENT) {
            perror("Menghapus pending");
            result = -1;
        } else if (coinpulse_sync_parent(PENDING_FILE) < 0) {
            perror("Menyinkronkan penghapusan pending");
            result = -1;
        }
    }

    return result;
}


//soket


/* Remove only a stale socket node; never unlink an unexpected file or symlink. */
static int remove_stale_socket_path(void)
{
    struct stat st;

    if (lstat(SOCKET_FILE, &st) < 0)
        return errno == ENOENT ? 0 : -1;
    if (!S_ISSOCK(st.st_mode)) {
        errno = EINVAL;
        return -1;
    }
    return unlink(SOCKET_FILE);
}

/*
 * Unix socket descriptors and filesystem socket nodes have different inode
 * identities on Linux. Record the pathname inode immediately after bind,
 * then compare later cleanup against that saved filesystem identity.
 */
static struct stat owned_socket_path;
static int owned_socket_path_valid;

static int capture_owned_socket_path(void)
{
    if (lstat(SOCKET_FILE, &owned_socket_path) < 0)
        return -1;
    if (!S_ISSOCK(owned_socket_path.st_mode)) {
        errno = EINVAL;
        return -1;
    }
    owned_socket_path_valid = 1;
    return 0;
}

/* Remove the pathname only while it still identifies the socket node we bound. */
static int remove_owned_socket_path(void)
{
    struct stat path;

    if (!owned_socket_path_valid) {
        errno = EINVAL;
        return -1;
    }
    if (lstat(SOCKET_FILE, &path) < 0)
        return errno == ENOENT ? 0 : -1;
    if (!S_ISSOCK(path.st_mode) ||
        path.st_dev != owned_socket_path.st_dev ||
        path.st_ino != owned_socket_path.st_ino) {
        errno = ESTALE;
        return -1;
    }
    if (unlink(SOCKET_FILE) < 0)
        return -1;
    owned_socket_path_valid = 0;
    return 0;
}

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

    if (snprintf(addr.sun_path, sizeof(addr.sun_path),
                 "%s", SOCKET_FILE) >= sizeof(addr.sun_path)) {
        fprintf(stderr, "Path Unix socket terlalu panjang!\n");
        close(fd);
        return -1;
    }

    if (remove_stale_socket_path() < 0) {
        perror("Path socket lama bukan socket yang aman dihapus");
        close(fd);
        return -1;
    }

    if (bind(fd, (struct sockaddr *)&addr,
             sizeof(addr)) < 0) {
        perror("Gagal bind socket");
        close(fd);
        return -1;
    }

    if (capture_owned_socket_path() < 0) {
        perror("Gagal merekam identitas path socket yang baru di-bind");
        close(fd);
        return -1;
    }

    if (chmod(SOCKET_FILE, 0600) < 0) {
        perror("Gagal mengatur permission socket");
        (void)remove_owned_socket_path();
        close(fd);
        return -1;
    }

    if (listen(fd, 4) < 0) {
        perror("Gagal listen socket");
        (void)remove_owned_socket_path();
        close(fd);
        return -1;
    }

    int flags = fcntl(fd, F_GETFL, 0);

    if (flags < 0 ||
        fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        perror("Gagal mengatur socket nonblocking");
        (void)remove_owned_socket_path();
        close(fd);
        return -1;
    }

    printf("Unix socket aktif: %s\n", SOCKET_FILE);
    fflush(stdout);

    return fd;
}


static int valid_mac(const char *mac)
{
    if (strlen(mac) != 17)
        return 0;

    for (int i = 0; i < 17; i++) {
        if (i == 2 || i == 5 || i == 8 ||
            i == 11 || i == 14) {
            if (mac[i] != ':')
                return 0;
        } else {
            if (!((mac[i] >= '0' && mac[i] <= '9') ||
                  (mac[i] >= 'a' && mac[i] <= 'f') ||
                  (mac[i] >= 'A' && mac[i] <= 'F')))
                return 0;
        }
    }

    return 1;
}



static void handle_start(
    const char *ip, const char *mac,
    char *response, size_t response_size
)
{
    struct in_addr addr;
    int event_lockfd = -1, state_lockfd = -1;
    int resumed = 0;
    PaymentState state;

    if (inet_pton(AF_INET, ip, &addr) != 1 || !valid_mac(mac)) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"invalid_identity\"}\n");
        return;
    }

    /* Lock lifecycle selalu event queue -> payment state. */
    event_lockfd = open_lock_file(LOCK_FILE);
    if (event_lockfd < 0) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"event_lock_open_failed\"}\n");
        goto out;
    }
    while (flock(event_lockfd, LOCK_EX) < 0) {
        if (errno == EINTR) continue;
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"event_lock_failed\"}\n");
        goto out;
    }

    /* Selesaikan antrean sebelum membaca/membuat sesi. */
    if (flush_event_queue() < 0) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"event_flush_failed\"}\n");
        goto out;
    }

    state_lockfd = lock_payment_state();
    if (state_lockfd < 0) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"state_lock_failed\"}\n");
        goto out;
    }
    if (load_state(&state) < 0) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"state_read_failed\"}\n");
        goto out;
    }

    long long now = (long long)time(NULL);
    if (now <= 0) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"clock_error\"}\n");
        goto out;
    }
    if (state.committed == 1) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"commit_pending\"}\n");
        goto out;
    }

    if (state.active) {
        if (strcmp(state.owner_ip, ip) != 0 ||
            strcasecmp(state.owner_mac, mac) != 0) {
            snprintf(response, response_size,
                     "{\"success\":false,\"error\":\"session_busy\"}\n");
            goto out;
        }
        if (now >= state.coin_deadline) {
            snprintf(response, response_size,
                     "{\"success\":false,\"error\":\"coin_window_expired\"}\n");
            goto out;
        }
        resumed = 1;
    } else {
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

    /*
     * START baru membuat coin window. START ulang dari pemilik sesi
     * yang sama tidak boleh memperpanjang deadline; hanya event koin
     * valid yang boleh menggesernya.
     */
    if (!resumed) {
        if (now > LLONG_MAX - coin_window_duration) {
            snprintf(response, response_size,
                     "{\"success\":false,\"error\":\"clock_overflow\"}\n");
            goto out;
        }
        state.coin_deadline = now + coin_window_duration;
        if (save_state(&state) < 0) {
            snprintf(response, response_size,
                     "{\"success\":false,\"error\":\"state_save_failed\"}\n");
            goto out;
        }
    }

    unlock_payment_state(state_lockfd);
    state_lockfd = -1;

    /* Event lock mencegah CANCEL/COMMIT/expiry menyela START TX_LOW. */
    if (resumed) {
        /*
         * Pulihkan worker hanya untuk sisa deadline tersimpan.
         * Jangan gunakan --restart karena itu dapat memulai timer penuh
         * dan melampaui coin_deadline.
         */
        if (tx_low_stop_checked("START ulang sesi aktif") < 0 ||
            tx_low_start_for_deadline(state.coin_deadline) < 0) {
            tx_low_stop_checked("cleanup START ulang sesi aktif");
            snprintf(response, response_size,
                     "{\"success\":false,\"error\":\"tx_low_not_ready\"}\n");
            goto out;
        }
    } else if (tx_low_control(TX_LOW_START) < 0) {
        tx_low_stop_checked("START gagal atau READY tidak tercapai");
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"tx_low_not_ready\"}\n");
        goto out;
    }

    if (tx_low_wait_ready() < 0) {
        tx_low_stop_checked("START gagal atau READY tidak tercapai");
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"tx_low_not_ready\"}\n");
        goto out;
    }

    snprintf(response, response_size,
             "{\"success\":true,\"action\":\"%s\","
             "\"active\":%d,\"balance\":%lld,"
             "\"coin_deadline\":%lld}\n",
             resumed ? "resumed" : "started",
             state.active, state.balance, state.coin_deadline);

out:
    if (state_lockfd >= 0) unlock_payment_state(state_lockfd);
    if (event_lockfd >= 0) {
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
    }
}static void serve_socket_once(int server_fd)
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
    struct stat intent_st;
    /* lstat treats symlinks and unexpected objects as present. */
    if (lstat(INTENT_FILE, &intent_st) == 0 || errno != ENOENT) {
        fprintf(stderr, "Intent event ada/tidak dapat diperiksa; queue ditahan.\n");
        errno = EBUSY;
        return -1;
    }
    if (lstat(INTENT_TEMP_FILE, &intent_st) == 0 || errno != ENOENT) {
        fprintf(stderr, "Intent temp ada/tidak dapat diperiksa; queue ditahan.\n");
        errno = EBUSY;
        return -1;
    }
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
    int event_lockfd = open_lock_file(LOCK_FILE);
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

    /* Reopen an interrupted guard only after syncing the state directory. */
    if (state_guard_reconcile() < 0) {
        fprintf(stderr, "Recovery: payment state guard tetap tertutup.\n");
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
        tx_low_reconciled_event_id = state.last_event_id;
        tx_low_reconciled_valid = 1;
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
             TX_LOW_BIN " --start-for %d >/dev/null 2>&1 &",
             (int)remaining);
    if (tx_low_control(command) < 0) {
        fprintf(stderr, "Recovery: gagal menjalankan TX_LOW.\n");
        return -1;
    }
    if (tx_low_wait_ready() < 0) {
        fprintf(stderr,
                "Recovery: TX_LOW gagal mencapai READY.\n");
        tx_low_stop_checked("pemulihan setelah READY gagal");
        return -1;
    }

    tx_low_reconciled_event_id = state.last_event_id;
    tx_low_reconciled_valid = 1;

    printf("Recovery: TX_LOW dimulai kembali selama %d detik.\n",
           (int)remaining);
    return 0;
}

/*
 * Pemeriksaan berkala worker TX_LOW.
 * Memakai urutan lock event -> state yang sama dengan START/COMMIT/CANCEL.
 */
static int ensure_active_tx_low(void)
{
    int event_lockfd = open_lock_file(LOCK_FILE);
    int state_lockfd;
    int result = 0;
    int worker_ready;
    int worker_markers;
    PaymentState state;
    long long now;

    if (state_guard_reconcile() < 0) {
        tx_low_reconciled_valid = 0;
        tx_low_stop_checked("payment state guard tertutup pada health check");
        return -1;
    }

    if (event_lockfd < 0) {
        tx_low_reconciled_valid = 0;
        tx_low_stop_checked("event lock tidak tersedia pada health check");
        return -1;
    }

    while (flock(event_lockfd, LOCK_EX) < 0) {
        if (errno == EINTR)
            continue;
        close(event_lockfd);
        tx_low_reconciled_valid = 0;
        tx_low_stop_checked("event lock gagal dikunci pada health check");
        return -1;
    }

    state_lockfd = lock_payment_state();
    if (state_lockfd < 0) {
        result = -1;
        goto out;
    }

    if (load_state(&state) < 0) {
        unlock_payment_state(state_lockfd);
        result = -1;
        goto out;
    }

    now = (long long)time(NULL);
    unlock_payment_state(state_lockfd);

    if (now <= 0) {
        result = -1;
        goto out;
    }

    worker_ready =
        (system(TX_LOW_BIN " --status >/dev/null 2>&1") == 0);
    worker_markers =
        (access("/var/run/tx_low.pid", F_OK) == 0 ||
         access("/var/run/tx_low.ready", F_OK) == 0);

    if (state.active == 1 && state.committed == 0 &&
        state.coin_deadline > now) {

        if (!tx_low_reconciled_valid ||
            tx_low_reconciled_event_id != state.last_event_id ||
            !worker_ready) {

            if (tx_low_stop_checked(
                    "pemeriksaan berkala worker TX_LOW") < 0) {
                result = -1;
            } else if (tx_low_start_for_deadline(
                           state.coin_deadline) < 0) {
                fprintf(stderr,
                        "Health check: TX_LOW gagal dipulihkan sampai READY.\n");
                tx_low_stop_checked(
                    "cleanup health check TX_LOW gagal");
                result = -1;
            } else {
                tx_low_reconciled_event_id = state.last_event_id;
                tx_low_reconciled_valid = 1;
            }
        }
    } else {
        if (worker_ready || worker_markers) {
            if (tx_low_stop_checked(
                    "memastikan TX_LOW berhenti tanpa sesi aktif") < 0)
                result = -1;
        }

        if (result == 0) {
            tx_low_reconciled_event_id = state.last_event_id;
            tx_low_reconciled_valid = 1;
        }
    }

out:
    if (result < 0) {
        /*
         * If state could not be validated, keeping the coin acceptor active
         * is unsafe. Fail closed and require a later successful reconciliation.
         */
        tx_low_reconciled_valid = 0;
        if (tx_low_stop_checked(
                "health check gagal memvalidasi payment state") < 0) {
            fprintf(stderr,
                    "CRITICAL: TX_LOW belum terkonfirmasi STOP setelah health-check gagal.\\n");
        }
    }
    flock(event_lockfd, LOCK_UN);
    close(event_lockfd);
    return result;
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
    int event_lockfd = open_lock_file(LOCK_FILE);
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

    int save_result = save_state(&state);
    if (save_result < 0 && save_result != -2) {
        snprintf(response, response_size,
                 "{\"success\":false,\"error\":\"state_save_failed\"}\n");
        unlock_payment_state(state_lockfd);
        flock(event_lockfd, LOCK_UN);
        close(event_lockfd);
        return;
    }

    int state_sync_uncertain = (save_result == -2);

    int committed = state.committed;
    long long paid_amount = state.paid_amount;
    long long expires_at = state.expires_at;
    unlock_payment_state(state_lockfd);

    /*
     * State rename has published COMMIT even when parent-directory fsync
     * failed. Always stop TX_LOW in that case; never leave coin collection
     * running after a committed state became visible.
     */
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

    if (state_sync_uncertain) {
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"state_sync_uncertain\","
                 "\"committed\":%d,\"paid_amount\":%lld,"
                 "\"duration_minutes\":%lld,\"expires_at\":%lld}\n",
                 committed, paid_amount, duration_minutes, expires_at);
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

    int save_result = save_state(&state);

    if (save_result < 0) {
        snprintf(response, response_size,
                 "{\"success\":false,"
                 "\"error\":\"%s\"}\n",
                 save_result == -2 ? "state_sync_uncertain" :
                                     "state_save_failed");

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

    int event_lockfd = open_lock_file(LOCK_FILE);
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
    int save_result = save_state(&state);
    if (save_result < 0) {
        unlock_payment_state(state_lockfd);

        /*
         * -2 means rename already published the cleared state, but the
         * parent-directory fsync failed. Do not restart TX_LOW: doing so
         * could accept new coins after CANCEL has visibly cleared the
         * session. A later reboot will recover from whichever state the
         * filesystem actually retained.
         */
        if (save_result == -2) {
            snprintf(response, response_size,
                     "{\"success\":false,"
                     "\"error\":\"state_sync_uncertain\"}\n");
        } else if (tx_low_start_for_deadline(original_deadline) < 0) {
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
    int daemon_lockfd = acquire_daemon_lock();
    if (daemon_lockfd < 0) {
        fprintf(stderr,
                "Paymentd: instance lain masih aktif atau daemon lock gagal; keluar.\n");
        return 1;
    }

    if (install_signal_handlers() < 0) {
        perror("Paymentd: gagal memasang signal handler");
        return 1;
    }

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

    /*
     * Selesaikan recovery sebelum socket dibuka agar tidak ada perintah
     * yang mengantre saat state dan TX_LOW belum direkonsiliasi.
     */
    if (recover_tx_low() < 0) {
        fprintf(stderr,
                "Paymentd: recovery TX_LOW gagal; daemon dibatalkan.\n");
        return 1;
    }

    int socket_fd = setup_socket();

    if (socket_fd < 0) {
        fprintf(stderr,
                "Paymentd: socket gagal dibuka setelah recovery; TX_LOW dihentikan.\n");
        if (tx_low_stop_checked("socket setup failure") < 0)
            fprintf(stderr,
                    "CRITICAL: TX_LOW tidak berhasil dihentikan setelah socket gagal.\n");
        return 1;
    }

    if (!running) {
        int stop_result = tx_low_stop_checked("startup interrupted");
        (void)remove_owned_socket_path();
        close(socket_fd);
        return stop_result == 0 ? 0 : 1;
    }

    ready_lock_fd = acquire_ready_lock();
    if (ready_lock_fd < 0) {
        fprintf(stderr,
                "Paymentd: gagal menandai readiness; TX_LOW dihentikan.\n");
        if (tx_low_stop_checked("readiness lock failure") < 0)
            fprintf(stderr,
                    "CRITICAL: TX_LOW belum terkonfirmasi STOP.\n");
        (void)remove_owned_socket_path();
        close(socket_fd);
        return 1;
    }

    printf("Sistem siap memproses antrean.\n");
    fflush(stdout);

    while (running) {
        expire_payment_session();

        if (ensure_active_tx_low() < 0) {
            fprintf(stderr,
                    "Health check: TX_LOW belum dapat dipastikan aman.\n");
        }

        serve_socket_once(socket_fd);

        if (rotate_queue() < 0) {
            fprintf(stderr,
                    "Flush event queue gagal, akan dicoba kembali.\n");
        }

        sleep(1);
    }

    /* Mark the backend not-ready before shutdown begins. */
    if (ready_lock_fd >= 0) {
        close(ready_lock_fd);
        ready_lock_fd = -1;
    }

    int stop_result = tx_low_stop_checked("shutdown paymentd");
    (void)remove_owned_socket_path();
    close(socket_fd);

    if (stop_result < 0) {
        fprintf(stderr,
                "Paymentd keluar dengan status gagal karena TX_LOW "
                "belum mengonfirmasi STOP.\n");
        return 1;
    }

    printf("Paymentd berhenti.\n");
    close(daemon_lockfd);
    return 0;
    
}
