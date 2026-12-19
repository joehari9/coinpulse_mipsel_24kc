#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/types.h>
#include <sys/time.h>
#include <unistd.h>

#include "coinpulse_paths.h"

#ifndef SOCKET_FILE
#define SOCKET_FILE "/tmp/paymentd.sock"
#endif
#ifndef DAEMON_LOCK_FILE
#define DAEMON_LOCK_FILE "/var/run/statusd.lock"
#endif
#define BACKLOG 8
#define CLIENT_READ_TIMEOUT_SEC 2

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

static volatile sig_atomic_t running = 1;
static int server_fd = -1;
static int socket_created = 0;
static int daemon_lock_fd = -1;

/*
 * Readiness is separate from persisted-state availability. paymentd holds
 * this exclusive flock only after startup recovery and control-socket setup.
 */
static int paymentd_is_ready(void)
{
    int fd = open(PAYMENTD_READY_LOCK_FILE, O_RDWR | O_CREAT, 0600);
    int ready = 0;
    if (fd < 0)
        return 0;
    if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
        if (errno == EWOULDBLOCK || errno == EAGAIN)
            ready = 1;
    } else {
        (void)flock(fd, LOCK_UN);
    }
    close(fd);
    return ready;
}

static int acquire_daemon_lock(void)
{
    int fd = open(DAEMON_LOCK_FILE, O_RDWR | O_CREAT, 0600);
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

static void handle_signal(int sig)
{
    (void)sig;
    running = 0;
    if (server_fd >= 0)
        close(server_fd);
    server_fd = -1;
}

static int expect_text(const char **p, const char *text)
{
    size_t n = strlen(text);
    if (strncmp(*p, text, n) != 0)
        return -1;
    *p += n;
    return 0;
}

static int parse_uint(const char **p, unsigned long long *value)
{
    char *end;
    unsigned long long v;

    if (**p < '0' || **p > '9')
        return -1;
    errno = 0;
    v = strtoull(*p, &end, 10);
    if (errno == ERANGE || end == *p)
        return -1;
    *value = v;
    *p = end;
    return 0;
}

static int parse_ll(const char **p, long long *value)
{
    unsigned long long v;
    if (parse_uint(p, &v) < 0 || v > LLONG_MAX)
        return -1;
    *value = (long long)v;
    return 0;
}

static int parse_int(const char **p, int *value)
{
    unsigned long long v;
    if (parse_uint(p, &v) < 0 || v > INT_MAX)
        return -1;
    *value = (int)v;
    return 0;
}

static int parse_string(const char **p, char *out, size_t cap)
{
    size_t n = 0;
    if (**p != '"')
        return -1;
    (*p)++;
    while (**p != '\0' && **p != '"') {
        unsigned char c = (unsigned char)**p;
        if (c < 0x20 || c == '\\' || n + 1 >= cap)
            return -1;
        out[n++] = **p;
        (*p)++;
    }
    if (**p != '"')
        return -1;
    (*p)++;
    out[n] = '\0';
    return 0;
}

static int parse_state_line(const char *line, PaymentState *s, int fields)
{
    const char *p = line;

    memset(s, 0, sizeof(*s));
    strcpy(s->owner_ip, "-");
    strcpy(s->owner_mac, "-");

    if (expect_text(&p, "{\"active\":") < 0 ||
        parse_int(&p, &s->active) < 0 ||
        expect_text(&p, ",\"balance\":") < 0 ||
        parse_ll(&p, &s->balance) < 0 ||
        expect_text(&p, ",\"last_event_id\":") < 0 ||
        parse_uint(&p, &s->last_event_id) < 0 ||
        expect_text(&p, ",\"started_at\":") < 0 ||
        parse_ll(&p, &s->started_at) < 0 ||
        expect_text(&p, ",\"expires_at\":") < 0 ||
        parse_ll(&p, &s->expires_at) < 0)
        return -1;

    if (fields >= 8) {
        if (expect_text(&p, ",\"coin_deadline\":") < 0 ||
            parse_ll(&p, &s->coin_deadline) < 0 ||
            expect_text(&p, ",\"owner_ip\":") < 0 ||
            parse_string(&p, s->owner_ip, sizeof(s->owner_ip)) < 0 ||
            expect_text(&p, ",\"owner_mac\":") < 0 ||
            parse_string(&p, s->owner_mac, sizeof(s->owner_mac)) < 0)
            return -1;
    }

    if (fields == 11) {
        if (expect_text(&p, ",\"committed\":") < 0 ||
            parse_int(&p, &s->committed) < 0 ||
            expect_text(&p, ",\"paid_amount\":") < 0 ||
            parse_ll(&p, &s->paid_amount) < 0 ||
            expect_text(&p, ",\"committed_at\":") < 0 ||
            parse_ll(&p, &s->committed_at) < 0)
            return -1;
    }

    if (expect_text(&p, "}") < 0)
        return -1;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        p++;
    return (*p == '\0') ? 0 : -1;
}

static int valid_mac(const char *mac)
{
    int i;
    if (strlen(mac) != 17)
        return 0;
    for (i = 0; i < 17; i++) {
        if (i == 2 || i == 5 || i == 8 || i == 11 || i == 14) {
            if (mac[i] != ':')
                return 0;
        } else if (!((mac[i] >= '0' && mac[i] <= '9') ||
                     (mac[i] >= 'a' && mac[i] <= 'f') ||
                     (mac[i] >= 'A' && mac[i] <= 'F'))) {
            return 0;
        }
    }
    return 1;
}

static int validate_state(const PaymentState *s, int fields)
{
    struct in_addr addr;
    long long units, duration;

    if ((s->active != 0 && s->active != 1) ||
        s->balance < 0 || s->balance % 500 != 0 ||
        s->started_at < 0 ||
        s->expires_at < 0 || s->coin_deadline < 0 ||
        s->committed < 0 || s->committed > 2 ||
        s->paid_amount < 0 || s->committed_at < 0)
        return -1;

    if (s->committed == 0) {
        if (s->paid_amount != 0 || s->committed_at != 0)
            return -1;
    } else {
        if (s->active != 0 || s->balance != 0 ||
            s->paid_amount <= 0 || s->paid_amount % 500 != 0 ||
            s->committed_at <= 0)
            return -1;
        units = s->paid_amount / 500;
        if (units > LLONG_MAX / 1800)
            return -1;
        duration = units * 1800;
        if (s->committed_at > LLONG_MAX - duration ||
            s->expires_at != s->committed_at + duration)
            return -1;
    }

    if (strcmp(s->owner_ip, "-") != 0) {
        if (inet_pton(AF_INET, s->owner_ip, &addr) != 1 ||
            !valid_mac(s->owner_mac))
            return -1;
    } else if (strcmp(s->owner_mac, "-") != 0) {
        return -1;
    }

    if (fields == 5 && s->active == 1)
        return -1;
    return 0;
}

/* Membaca state saja. Tidak pernah membuat, memigrasi, atau menulis state. */
static int read_state(PaymentState *state)
{
    int lockfd, result = -1, fields;
    FILE *fp = NULL;
    char line[512];
    PaymentState parsed;

    lockfd = open(STATE_LOCK_FILE, O_CREAT | O_RDWR, 0600);
    if (lockfd < 0)
        return -1;
    /*
     * statusd serves clients synchronously. Never let a delayed writer
     * hold the read-only status endpoint indefinitely: fail closed and
     * let SSE retry on its next poll.
     */
    int attempt;
    for (attempt = 0; attempt < 20; attempt++) {
        if (flock(lockfd, LOCK_SH | LOCK_NB) == 0)
            break;
        if (errno == EINTR)
            continue;
        if (errno != EWOULDBLOCK && errno != EAGAIN) {
            close(lockfd);
            return -1;
        }
        usleep(10000);
    }
    if (attempt == 20) {
        close(lockfd);
        errno = ETIMEDOUT;
        return -1;
    }

    fp = fopen(STATE_FILE, "r");
    if (!fp) {
        /*
         * State yang hilang bukan saldo nol. Hanya provisioning resmi
         * yang boleh membuat state awal.
         */
        goto done;
    }

    if (!fgets(line, sizeof(line), fp))
        goto done;
    if (!strchr(line, '\n') && !feof(fp))
        goto done;
    if (fgetc(fp) != EOF || ferror(fp))
        goto done;

    for (fields = 11; fields >= 5; fields -= 3) {
        if (parse_state_line(line, &parsed, fields) == 0 &&
            validate_state(&parsed, fields) == 0) {
            *state = parsed;
            result = 0;
            break;
        }
    }

done:
    if (fp)
        fclose(fp);
    (void)flock(lockfd, LOCK_UN);
    close(lockfd);
    return result;
}

static int write_all(int fd, const char *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        off += (size_t)n;
    }
    return 0;
}

static void serve_client(int fd)
{
    char command[32];
    size_t used = 0;
    char ch = '\0';
    ssize_t n;
    PaymentState s;
    int ready_before, ready_after;
    char response[512];
    struct timeval read_timeout;

    read_timeout.tv_sec = CLIENT_READ_TIMEOUT_SEC;
    read_timeout.tv_usec = 0;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO,
                   &read_timeout, sizeof(read_timeout)) < 0) {
        perror("setsockopt SO_RCVTIMEO");
        return;
    }

    while (used + 1 < sizeof(command)) {
        n = read(fd, &ch, 1);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return;
        if (ch == '\n')
            break;
        if (ch == '\r' || ch == '\0')
            return;
        command[used++] = ch;
    }
    if (used + 1 >= sizeof(command) || ch != '\n')
        return;
    command[used] = '\0';

    if (strcmp(command, "STATUS") != 0) {
        static const char error[] =
            "{\"success\":false,\"error\":\"unsupported_command\"}\n";
        (void)write_all(fd, error, sizeof(error) - 1);
        return;
    }

    /* Bracket the snapshot read so startup/shutdown transitions fail closed. */
    ready_before = paymentd_is_ready();

    if (read_state(&s) < 0) {
        static const char error[] =
            "{\"success\":false,\"error\":\"state_unavailable\"}\n";
        (void)write_all(fd, error, sizeof(error) - 1);
        return;
    }

    ready_after = paymentd_is_ready();

    snprintf(response, sizeof(response),
        "{\"success\":true,\"active\":%d,\"balance\":%lld,"
        "\"last_event_id\":%llu,\"started_at\":%lld,"
        "\"expires_at\":%lld,\"coin_deadline\":%lld,"
        "\"owner_ip\":\"%s\",\"owner_mac\":\"%s\","
        "\"committed\":%d,\"paid_amount\":%lld,"
        "\"committed_at\":%lld,\"ready\":%s}\n",
        s.active, s.balance, s.last_event_id, s.started_at,
        s.expires_at, s.coin_deadline, s.owner_ip, s.owner_mac,
        s.committed, s.paid_amount, s.committed_at,
        (ready_before && ready_after) ? "true" : "false");

    (void)write_all(fd, response, strlen(response));
}

static int remove_stale_socket(void)
{
    struct sockaddr_un addr;
    struct stat before, after;
    int probe, saved_errno;

    if (lstat(SOCKET_FILE, &before) < 0)
        return errno == ENOENT ? 0 : -1;
    if (!S_ISSOCK(before.st_mode)) {
        errno = EEXIST;
        return -1;
    }

    probe = socket(AF_UNIX, SOCK_STREAM, 0);
    if (probe < 0)
        return -1;

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(SOCKET_FILE) >= sizeof(addr.sun_path)) {
        close(probe);
        errno = ENAMETOOLONG;
        return -1;
    }
    strcpy(addr.sun_path, SOCKET_FILE);

    if (connect(probe, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
        close(probe);
        errno = EADDRINUSE;
        return -1;
    }
    saved_errno = errno;
    close(probe);
    if (saved_errno != ECONNREFUSED && saved_errno != ENOENT) {
        errno = saved_errno;
        return -1;
    }

    if (lstat(SOCKET_FILE, &after) < 0)
        return errno == ENOENT ? 0 : -1;
    if (!S_ISSOCK(after.st_mode) ||
        before.st_dev != after.st_dev ||
        before.st_ino != after.st_ino) {
        errno = EAGAIN;
        return -1;
    }
    if (unlink(SOCKET_FILE) < 0)
        return -1;

    fprintf(stderr, "Socket sisa yang tidak aktif dibersihkan: %s\n",
            SOCKET_FILE);
    return 0;
}

static int setup_socket(void)
{
    struct sockaddr_un addr;

    if (remove_stale_socket() < 0) {
        fprintf(stderr, "Socket aktif atau path tidak aman; tidak dihapus: %s\n",
                SOCKET_FILE);
        return -1;
    }

    server_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (server_fd < 0) {
        perror("socket");
        return -1;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(SOCKET_FILE) >= sizeof(addr.sun_path)) {
        errno = ENAMETOOLONG;
        perror("socket path");
        close(server_fd);
        server_fd = -1;
        return -1;
    }
    strcpy(addr.sun_path, SOCKET_FILE);

    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(server_fd);
        server_fd = -1;
        return -1;
    }
    socket_created = 1;

    if (chmod(SOCKET_FILE, 0660) < 0 || listen(server_fd, BACKLOG) < 0) {
        perror("chmod/listen");
        close(server_fd);
        server_fd = -1;
        unlink(SOCKET_FILE);
        socket_created = 0;
        return -1;
    }
    return 0;
}

int main(void)
{
    struct sigaction sa;
    int client_fd;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    daemon_lock_fd = acquire_daemon_lock();
    if (daemon_lock_fd < 0) {
        perror("Statusd: gagal memperoleh daemon lock; instance lain mungkin aktif");
        return 1;
    }

    if (setup_socket() < 0) {
        close(daemon_lock_fd);
        daemon_lock_fd = -1;
        return 1;
    }

    while (running) {
        client_fd = accept(server_fd, NULL, NULL);
        if (client_fd < 0) {
            if (errno == EINTR)
                continue;
            if (!running || errno == EBADF)
                break;
            if (errno == EINVAL)
                break;
            perror("accept");
            continue;
        }
        serve_client(client_fd);
        close(client_fd);
    }

    if (socket_created)
        unlink(SOCKET_FILE);
    if (daemon_lock_fd >= 0)
        close(daemon_lock_fd);
    return 0;
}
