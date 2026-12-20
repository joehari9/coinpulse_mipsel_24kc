#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <limits.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef TIOCSBRK
#define TIOCSBRK 0x5427
#endif

#ifndef TIOCCBRK
#define TIOCCBRK 0x5428
#endif

#define CONFIG_FILE "/etc/coinpulse/koin.conf"
#ifndef PID_FILE
#define PID_FILE "/var/run/tx_low.pid"
#endif
#ifndef READY_FILE
#define READY_FILE "/var/run/tx_low.ready"
#endif
#define RESTART_REQUEST_FILE "/var/run/tx_low.restart_request"
#define RESTART_ACK_FILE "/var/run/tx_low.restart_ack"
#define RESTART_LOCK_FILE "/var/run/tx_low.restart_lock"
#ifndef LIFECYCLE_LOCK_FILE
#define LIFECYCLE_LOCK_FILE "/var/run/tx_low.lifecycle.lock"
#endif
#define RESTART_REQUEST_TMP_FILE "/var/run/tx_low.restart_request.tmp"
#define RESTART_ACK_TMP_FILE "/var/run/tx_low.restart_ack.tmp"
#define MAX_DURATION 86400
#define MAX_LINE 256
#define MAX_PORT 128

static volatile sig_atomic_t stop_requested = 0;
static volatile sig_atomic_t restart_requested = 0;

static void handle_signal(int sig)
{
    if (sig == SIGINT || sig == SIGTERM)
        stop_requested = 1;
    else if (sig == SIGUSR1)
        restart_requested = 1;
}

static int install_signal_handlers(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);

    if (sigaction(SIGINT, &sa, NULL) < 0)
        return -1;

    if (sigaction(SIGTERM, &sa, NULL) < 0)
        return -1;

    if (sigaction(SIGUSR1, &sa, NULL) < 0)
        return -1;

    return 0;
}

static int read_config(char *device, size_t device_size,
                       int *duration)
{
    FILE *fp;
    char line[MAX_LINE];
    int found_port = 0;
    int found_duration = 0;

    fp = fopen(CONFIG_FILE, "r");
    if (!fp)
        return -1;

    while (fgets(line, sizeof(line), fp)) {
        char *key;
        char *value;
        char *end;
        long number;
        size_t len;

        key = line;

        while (*key == ' ' || *key == '\t')
            key++;

        if (*key == '#' || *key == '\n' || *key == '\0')
            continue;

        value = strchr(key, '=');
        if (!value)
            continue;

        *value++ = '\0';

        end = key + strlen(key);
        while (end > key &&
               (end[-1] == ' ' || end[-1] == '\t'))
            *--end = '\0';

        while (*value == ' ' || *value == '\t')
            value++;

        len = strcspn(value, "\r\n#");
        value[len] = '\0';

        while (len > 0 &&
               (value[len - 1] == ' ' || value[len - 1] == '\t'))
            value[--len] = '\0';

        if (strcmp(key, "PORT") == 0) {
            if (len == 0 || len >= device_size) {
                fclose(fp);
                return -1;
            }

            memcpy(device, value, len + 1);
            found_port = 1;
        }
        else if (strcmp(key, "TX_LOW_DURATION") == 0) {
            errno = 0;
            number = strtol(value, &end, 10);

            if (errno != 0 || end == value || *end != '\0' ||
                number <= 0 || number > MAX_DURATION) {
                fclose(fp);
                return -1;
            }

            *duration = (int)number;
            found_duration = 1;
        }
    }

    if (ferror(fp)) {
        fclose(fp);
        return -1;
    }

    fclose(fp);

    return (found_port && found_duration) ? 0 : -1;
}

/*
 * One lock serializes external START, STOP and RESTART operations.
 * The worker releases it immediately after READY is published; keeping
 * it for the worker lifetime would prevent --stop from acquiring it.
 */
static int acquire_lifecycle_lock(void)
{
    struct stat st;
    int fd = open(LIFECYCLE_LOCK_FILE,
                  O_RDWR | O_CREAT | O_NOFOLLOW, 0600);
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

    while (flock(fd, LOCK_EX) < 0) {
        if (errno == EINTR)
            continue;
        close(fd);
        return -1;
    }
    return fd;
}

static void release_lifecycle_lock(int fd)
{
    if (fd < 0)
        return;
    (void)flock(fd, LOCK_UN);
    close(fd);
}

#ifndef TX_LOW_IOCTL_CALL
#define TX_LOW_IOCTL_CALL ioctl
#endif

static int set_tx_break(int fd)
{
    return TX_LOW_IOCTL_CALL(fd, TIOCSBRK);
}

static int clear_tx_break(int fd)
{
    return TX_LOW_IOCTL_CALL(fd, TIOCCBRK);
}

static int remove_ready_file(void);

static int clear_break_and_remove_ready(int fd)
{
    if (clear_tx_break(fd) < 0)
        return -1;

    if (remove_ready_file() < 0)
        return -1;

    return 0;
}

static int process_is_tx_low(pid_t pid)
{
    char path[64];
    struct stat self_st;
    struct stat target_st;

    if (pid <= 1)
        return 0;

    if (stat("/proc/self/exe", &self_st) < 0)
        return 0;

    snprintf(path, sizeof(path), "/proc/%ld/exe", (long)pid);

    if (stat(path, &target_st) < 0)
        return 0;

    return self_st.st_dev == target_st.st_dev &&
           self_st.st_ino == target_st.st_ino;
}

static int read_numeric_pid_file(const char *path)
{
    FILE *fp;
    struct stat st;
    int fd;
    long pid;
    int ch;

    fd = open(path, O_RDONLY | O_NOFOLLOW);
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

    fp = fdopen(fd, "r");
    if (!fp) {
        close(fd);
        return -1;
    }

    if (fscanf(fp, "%ld", &pid) != 1 ||
        pid <= 1 || pid > 2147483647L) {
        fclose(fp);
        return -1;
    }

    do {
        ch = fgetc(fp);
    } while (ch == ' ' || ch == '\t' ||
             ch == '\r' || ch == '\n');

    if (ch != EOF) {
        fclose(fp);
        return -1;
    }

    fclose(fp);
    return (int)pid;
}

static int path_is_absent(const char *path)
{
    struct stat st;

    if (lstat(path, &st) == 0)
        return 0;

    if (errno == ENOENT)
        return 1;

    return -1;
}

static int read_pid(void)
{
    return read_numeric_pid_file(PID_FILE);
}

static int create_pid_file(void)
{
    int fd;
    char buffer[32];
    int len;
    int attempt;

    for (attempt = 0; attempt < 2; attempt++) {
        fd = open(PID_FILE, O_WRONLY | O_CREAT | O_EXCL, 0600);

        if (fd >= 0) {
            len = snprintf(buffer, sizeof(buffer), "%ld\n",
                           (long)getpid());

            if (write(fd, buffer, len) != len) {
                close(fd);
                unlink(PID_FILE);
                return -1;
            }

            close(fd);
            return 0;
        }

        if (errno != EEXIST)
            return -1;

        {
            int old_pid = read_pid();

            if (old_pid <= 1) {
                fprintf(stderr,
                        "PID file tidak valid. Periksa %s\n",
                        PID_FILE);
                return -1;
            }

            if (process_is_tx_low((pid_t)old_pid)) {
                fprintf(stderr,
                        "TX_LOW sudah aktif. Gunakan --restart "
                        "untuk mengulang timer.\n");
                return -2;
            }
            else {
                if (kill((pid_t)old_pid, 0) == 0 || errno == EPERM) {
                    fprintf(stderr,
                            "PID %d digunakan proses lain. "
                            "PID file tidak dihapus.\n", old_pid);
                    return -1;
                }

                if (errno != ESRCH) {
                    fprintf(stderr,
                            "Tidak dapat memastikan status PID %d.\n",
                            old_pid);
                    return -1;
                }
            }

            if (unlink(PID_FILE) < 0 && errno != ENOENT) {
                perror("Gagal membersihkan PID file lama");
                return -1;
            }
        }
    }

    return -1;
}

static int read_ready_pid(void)
{
    return read_numeric_pid_file(READY_FILE);
}

static int create_ready_file(void)
{
    int fd;
    char buffer[32];
    int len;

    fd = open(READY_FILE, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0)
        return -1;

    len = snprintf(buffer, sizeof(buffer), "%ld\n",
                   (long)getpid());

    if (write(fd, buffer, len) != len) {
        close(fd);
        unlink(READY_FILE);
        return -1;
    }

    close(fd);
    return 0;
}

static int remove_ready_file(void)
{
    int pid = read_ready_pid();

    if (pid != (int)getpid()) {
        errno = (pid < 0) ? EIO : EPERM;
        return -1;
    }

    if (unlink(READY_FILE) < 0)
        return -1;

    if (path_is_absent(READY_FILE) != 1) {
        errno = EIO;
        return -1;
    }

    return 0;
}

static void remove_pid_file(void)
{
    int pid = read_pid();

    if (pid == (int)getpid())
        unlink(PID_FILE);
}

static int tx_low_is_ready(void)
{
    int pid;
    int ready_pid;

    pid = read_pid();
    ready_pid = read_ready_pid();

    if (pid < 0 || ready_pid < 0)
        return 0;

    if (pid != ready_pid)
        return 0;

    if (!process_is_tx_low((pid_t)pid))
        return 0;

    return 1;
}
/* Signal only the process instance pinned by a pidfd. No kill(PID) fallback. */
#ifndef TX_LOW_PIDFD_OPEN_CALL
#if defined(SYS_pidfd_open)
#define TX_LOW_PIDFD_OPEN_CALL(pid, flags) syscall(SYS_pidfd_open, (pid), (flags))
#else
#define TX_LOW_PIDFD_OPEN_CALL(pid, flags) ((void)(pid), (void)(flags), errno = ENOSYS, -1L)
#endif
#endif

#ifndef TX_LOW_PIDFD_SEND_SIGNAL_CALL
#if defined(SYS_pidfd_send_signal)
#define TX_LOW_PIDFD_SEND_SIGNAL_CALL(pidfd, sig) syscall(SYS_pidfd_send_signal, (pidfd), (sig), (siginfo_t *)NULL, 0U)
#else
#define TX_LOW_PIDFD_SEND_SIGNAL_CALL(pidfd, sig) ((void)(pidfd), (void)(sig), errno = ENOSYS, -1L)
#endif
#endif

static int signal_tx_low_process(pid_t pid, int sig)
{
    long opened;
    long sent;
    int saved_errno;

    if (pid <= 1) {
        errno = EINVAL;
        return -1;
    }

    opened = TX_LOW_PIDFD_OPEN_CALL(pid, 0U);
    if (opened < 0)
        return -1;
    if (opened > INT_MAX) {
        (void)close((int)opened);
        errno = EOVERFLOW;
        return -1;
    }

    /* Revalidate after pidfd_open: the descriptor pins one process instance. */
    if (read_pid() != (int)pid || !tx_low_is_ready() ||
        !process_is_tx_low(pid)) {
        (void)close((int)opened);
        errno = ESTALE;
        return -1;
    }

    sent = TX_LOW_PIDFD_SEND_SIGNAL_CALL((int)opened, sig);
    saved_errno = errno;
    (void)close((int)opened);

    if (sent < 0) {
        errno = saved_errno;
        return -1;
    }

    return 0;
}

static int read_restart_record(const char *path,
                               pid_t *pid_out,
                               unsigned long *seq_out)
{
    FILE *fp;
    struct stat st;
    int fd;
    long pid;
    unsigned long seq;
    int c;

    fd = open(path, O_RDONLY | O_NOFOLLOW);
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

    fp = fdopen(fd, "r");
    if (!fp) {
        close(fd);
        return -1;
    }

    if (fscanf(fp, "%ld %lu", &pid, &seq) != 2 ||
        pid <= 1 || pid > INT_MAX || seq == 0) {
        fclose(fp);
        return -1;
    }

    do {
        c = fgetc(fp);
    } while (c == ' ' || c == '\t' ||
             c == '\r' || c == '\n');

    if (c != EOF) {
        fclose(fp);
        return -1;
    }

    fclose(fp);
    *pid_out = (pid_t)pid;
    *seq_out = seq;
    return 0;
}

static int write_restart_record(const char *path,
                                const char *tmp_path,
                                pid_t pid,
                                unsigned long seq)
{
    int fd;
    struct stat st;
    int len;
    int written = 0;
    char buffer[64];

    len = snprintf(buffer, sizeof(buffer), "%ld %lu\n",
                   (long)pid, seq);

    if (len <= 0 || (size_t)len >= sizeof(buffer))
        return -1;

    fd = open(tmp_path, O_WRONLY | O_CREAT | O_NOFOLLOW | O_NONBLOCK,
              0600);
    if (fd < 0)
        return -1;

    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
        int saved_errno = errno ? errno : EINVAL;
        close(fd);
        errno = saved_errno;
        return -1;
    }

    if (ftruncate(fd, 0) < 0) {
        int saved_errno = errno;
        close(fd);
        errno = saved_errno;
        return -1;
    }

    while (written < len) {
        int n = write(fd, buffer + written, len - written);

        if (n < 0) {
            if (errno == EINTR)
                continue;

            close(fd);
            unlink(tmp_path);
            return -1;
        }

        if (n == 0) {
            close(fd);
            unlink(tmp_path);
            return -1;
        }

        written += n;
    }

    if (close(fd) < 0) {
        unlink(tmp_path);
        return -1;
    }

    if (rename(tmp_path, path) < 0) {
        unlink(tmp_path);
        return -1;
    }

    return 0;
}

static int restart_tx_low(void)
{
    int lockfd = -1;
    int pid;
    int i;
    int result = 1;
    pid_t record_pid;
    pid_t ack_pid;
    unsigned long record_seq;
    unsigned long ack_seq;
    unsigned long seq = 1;

    lockfd = acquire_lifecycle_lock();
    if (lockfd < 0) {
        perror("Gagal memperoleh lifecycle lock TX_LOW untuk RESTART");
        return 1;
    }

    pid = read_pid();
    if (pid < 0 || !tx_low_is_ready()) {
        fprintf(stderr, "TX_LOW tidak aktif atau PID tidak valid.\n");
        goto out;
    }

    if (read_restart_record(RESTART_REQUEST_FILE,
                            &record_pid, &record_seq) == 0 &&
        record_pid == (pid_t)pid) {
        if (record_seq >= seq) {
            if (record_seq == ULONG_MAX) {
                fprintf(stderr, "Sequence restart TX_LOW habis.\n");
                goto out;
            }
            seq = record_seq + 1;
        }
    }

    if (read_restart_record(RESTART_ACK_FILE,
                            &ack_pid, &ack_seq) == 0 &&
        ack_pid == (pid_t)pid && ack_seq >= seq) {
        if (ack_seq == ULONG_MAX) {
            fprintf(stderr, "Sequence ACK TX_LOW habis.\n");
            goto out;
        }
        seq = ack_seq + 1;
    }

    if (write_restart_record(RESTART_REQUEST_FILE,
                             RESTART_REQUEST_TMP_FILE,
                             (pid_t)pid, seq) < 0) {
        perror("Gagal menulis request restart TX_LOW");
        goto out;
    }

    if (signal_tx_low_process((pid_t)pid, SIGUSR1) < 0) {
        perror("Gagal mengirim SIGUSR1 melalui pidfd ke TX_LOW");
        goto out;
    }

    for (i = 0; i < 5; i++) {
        if (read_restart_record(RESTART_ACK_FILE,
                                &ack_pid, &ack_seq) == 0 &&
            ack_pid == (pid_t)pid && ack_seq == seq) {
            printf("Restart TX_LOW berhasil. ACK=%lu\n", seq);
            result = 0;
            goto out;
        }
        sleep(1);
    }

    fprintf(stderr,
            "Timeout: ACK restart TX_LOW tidak diterima. Sequence=%lu\n",
            seq);

out:
    release_lifecycle_lock(lockfd);
    return result;
}

static int stop_tx_low(void)
{
    int pid;
    int i;
    int result = 1;
    int lockfd = acquire_lifecycle_lock();

    if (lockfd < 0) {
        perror("Gagal memperoleh lifecycle lock TX_LOW untuk STOP");
        return 1;
    }

    pid = read_pid();

    if (pid < 0) {
        int pid_absent = path_is_absent(PID_FILE);
        int ready_absent = path_is_absent(READY_FILE);

        if (pid_absent < 0 || ready_absent < 0) {
            perror("Gagal memeriksa marker PID/READY TX_LOW");
            goto out;
        }

        if (pid_absent && ready_absent) {
            printf("Proses TX_LOW tidak sedang berjalan.\\n");
            result = 0;
            goto out;
        }

        fprintf(stderr,
                "Marker PID/READY TX_LOW masih ada atau tidak valid. "
                "Periksa secara manual.\\n");
        goto out;
    }

    if (!tx_low_is_ready()) {
        fprintf(stderr,
                "TX_LOW tidak READY atau marker PID/READY tidak cocok. "
                "Tidak mengirim sinyal.\n");
        goto out;
    }

    if (signal_tx_low_process((pid_t)pid, SIGTERM) < 0) {
        perror("Gagal mengirim SIGTERM melalui pidfd ke TX_LOW");
        goto out;
    }

    printf("Perintah penghentian TX_LOW dikirim.\n");

    for (i = 0; i < 5; i++) {
        sleep(1);

        {
            int pid_absent = path_is_absent(PID_FILE);
            int ready_absent = path_is_absent(READY_FILE);

            if (pid_absent < 0 || ready_absent < 0) {
                perror("Gagal memeriksa marker PID/READY TX_LOW");
                goto out;
            }

            if (pid_absent && ready_absent) {
                printf("Proses TX_LOW sudah berhenti.\\n");
                result = 0;
                goto out;
            }
        }
    }

    fprintf(stderr,
            "TX_LOW belum mengonfirmasi penghentian dalam 5 detik.\n");

out:
    release_lifecycle_lock(lockfd);
    return result;
}

/*
 * Wait for one timer tick or a control signal without a check-then-sleep
 * race. Signals are blocked while flags are inspected; pselect atomically
 * installs a mask that allows them during the wait.
 *
 * Returns 0 for a one-second timer tick, 1 when a control signal is pending,
 * and -1 on an unexpected system error.
 */
static int wait_for_signal_or_tick(void)
{
    sigset_t block_set;
    sigset_t old_set;
    sigset_t wait_set;
    struct timespec timeout;
    int result;
    int saved_errno = 0;

    sigemptyset(&block_set);
    sigaddset(&block_set, SIGINT);
    sigaddset(&block_set, SIGTERM);
    sigaddset(&block_set, SIGUSR1);

    if (sigprocmask(SIG_BLOCK, &block_set, &old_set) < 0)
        return -1;

    if (stop_requested || restart_requested) {
        result = 1;
        goto restore_mask;
    }

    wait_set = old_set;
    sigdelset(&wait_set, SIGINT);
    sigdelset(&wait_set, SIGTERM);
    sigdelset(&wait_set, SIGUSR1);

    timeout.tv_sec = 1;
    timeout.tv_nsec = 0;

    result = pselect(0, NULL, NULL, NULL, &timeout, &wait_set);
    if (result < 0) {
        saved_errno = errno;
        if (saved_errno != EINTR)
            goto restore_error;
        result = 1;
    }

    if (stop_requested || restart_requested)
        result = 1;

restore_mask:
    if (sigprocmask(SIG_SETMASK, &old_set, NULL) < 0)
        return -1;

    if (stop_requested || restart_requested)
        return 1;

    return result;

restore_error:
    (void)sigprocmask(SIG_SETMASK, &old_set, NULL);
    errno = saved_errno;
    return -1;
}

static int process_restart_request(int duration,
                                   int *remaining,
                                   unsigned long *last_seq)
{
    pid_t request_pid;
    unsigned long request_seq;
    pid_t ack_pid;
    unsigned long ack_seq;

    if (read_restart_record(RESTART_REQUEST_FILE,
                            &request_pid, &request_seq) < 0)
        return 0;

    if (request_pid != getpid() || request_seq <= *last_seq)
        return 0;

    if (read_restart_record(RESTART_ACK_FILE,
                            &ack_pid, &ack_seq) == 0 &&
        ack_pid == getpid() && ack_seq == request_seq) {
        *last_seq = request_seq;
        return 0;
    }

    *remaining = duration;

    if (write_restart_record(RESTART_ACK_FILE,
                             RESTART_ACK_TMP_FILE,
                             getpid(), request_seq) < 0) {
        fprintf(stderr, "Gagal menulis ACK restart TX_LOW.\n");
        return -1;
    }

    *last_seq = request_seq;

    printf("Timer TX_LOW dimulai ulang: %d detik. ACK=%lu\n",
           duration, request_seq);
    fflush(stdout);

    return 1;
}

int main(int argc, char *argv[])
{
    char device[MAX_PORT];
    int duration = 0;
    int custom_duration = 0;
    int fd;
    int remaining;
    unsigned long last_restart_seq = 0;
    int exit_status = 0;
    int pid_result;
    int lifecycle_lockfd = -1;
    sigset_t block_set;
    sigset_t old_set;

    if (argc == 2 && strcmp(argv[1], "--status") == 0) {
        if (tx_low_is_ready()) {
            printf("TX_LOW READY. PID=%d\n", read_pid());
            return 0;
        }

        printf("TX_LOW NOT READY.\n");
        return 1;
    }

    if (argc == 2 && strcmp(argv[1], "--check") == 0) {
        if (read_config(device, sizeof(device), &duration) < 0) {
            fprintf(stderr, "Konfigurasi tidak valid.\n");
            return 1;
        }

        printf("PORT=%s\n", device);
        printf("TX_LOW_DURATION=%d\n", duration);
        printf("Konfigurasi valid.\n");
        return 0;
    }

    if (argc == 2 && strcmp(argv[1], "--restart") == 0)
        return restart_tx_low();

    if (argc == 2 && strcmp(argv[1], "--stop") == 0)
        return stop_tx_low();

    if (argc == 3 && strcmp(argv[1], "--start-for") == 0) {
        char *endptr;
        long value;

        errno = 0;
        value = strtol(argv[2], &endptr, 10);

        if (errno != 0 || endptr == argv[2] ||
            *endptr != '\0' ||
            value < 1 || value > MAX_DURATION) {
            fprintf(stderr, "Durasi --start-for tidak valid.\n");
            return 1;
        }

        custom_duration = (int)value;
    }
    else if (argc != 1) {
        fprintf(stderr,
                "Penggunaan: %s [--status | --check | --restart | --stop | --start-for DETIK]\n",
                argv[0]);
        return 1;
    }

    if (read_config(device, sizeof(device), &duration) < 0) {
        fprintf(stderr, "Gagal membaca konfigurasi CoinPulse.\n");
        return 1;
    }

    if (install_signal_handlers() < 0) {
        perror("Gagal memasang signal handler");
        return 1;
    }

    lifecycle_lockfd = acquire_lifecycle_lock();
    if (lifecycle_lockfd < 0) {
        perror("Gagal memperoleh lifecycle lock TX_LOW untuk START");
        return 1;
    }

    if (access(READY_FILE, F_OK) == 0) {
        fprintf(stderr,
                "READY file sudah ada. Periksa %s sebelum START.\n",
                READY_FILE);
        release_lifecycle_lock(lifecycle_lockfd);
        return 1;
    }

    if (errno != ENOENT) {
        perror("Gagal memeriksa READY file");
        release_lifecycle_lock(lifecycle_lockfd);
        return 1;
    }

    pid_result = create_pid_file();

    if (pid_result == -2) {
        release_lifecycle_lock(lifecycle_lockfd);
        return 1;
    }

    if (pid_result < 0) {
        fprintf(stderr, "Gagal membuat PID file. Periksa %s\n",
                PID_FILE);
        release_lifecycle_lock(lifecycle_lockfd);
        return 1;
    }

    fd = open(device, O_RDWR | O_NOCTTY | O_NONBLOCK);

    if (fd < 0) {
        perror("Gagal membuka port serial");
        remove_pid_file();
        release_lifecycle_lock(lifecycle_lockfd);
        return 1;
    }

    sigemptyset(&block_set);
    sigaddset(&block_set, SIGINT);
    sigaddset(&block_set, SIGTERM);

    if (sigprocmask(SIG_BLOCK, &block_set, &old_set) < 0) {
        perror("Gagal memblokir sinyal sementara");
        close(fd);
        remove_pid_file();
        release_lifecycle_lock(lifecycle_lockfd);
        return 1;
    }

    if (stop_requested) {
        sigprocmask(SIG_SETMASK, &old_set, NULL);
        close(fd);
        remove_pid_file();
        release_lifecycle_lock(lifecycle_lockfd);
        return 0;
    }

    if (set_tx_break(fd) < 0) {
        int clear_result;

        perror("Gagal mengaktifkan TX BREAK");
        clear_result = clear_tx_break(fd);
        if (clear_result < 0) {
            perror("CRITICAL: gagal memastikan TX BREAK kembali normal");
            fprintf(stderr,
                    "PID file dipertahankan sebagai penanda kegagalan.\n");
        }
        sigprocmask(SIG_SETMASK, &old_set, NULL);
        close(fd);
        if (clear_result == 0)
            remove_pid_file();
        release_lifecycle_lock(lifecycle_lockfd);
        return 1;
    }

    if (create_ready_file() < 0) {
        int clear_result;

        perror("Gagal membuat TX_LOW readiness file");
        clear_result = clear_tx_break(fd);
        if (clear_result < 0) {
            perror("CRITICAL: gagal mengembalikan TX ke kondisi normal");
            fprintf(stderr,
                    "PID file dipertahankan sebagai penanda kegagalan.\n");
        }
        sigprocmask(SIG_SETMASK, &old_set, NULL);
        close(fd);
        if (clear_result == 0)
            remove_pid_file();
        release_lifecycle_lock(lifecycle_lockfd);
        return 1;
    }

    /* READY is published; release the lifecycle lock before worker loop. */
    release_lifecycle_lock(lifecycle_lockfd);
    lifecycle_lockfd = -1;

    if (sigprocmask(SIG_SETMASK, &old_set, NULL) < 0) {
        perror("Gagal memulihkan signal mask");
        exit_status = 1;
        stop_requested = 1;
    }

    remaining = (custom_duration > 0) ? custom_duration : duration;

    printf("TXD LOW pada %s selama %d detik.\n",
           device,
           (custom_duration > 0) ? custom_duration : duration);

    fflush(stdout);
    while (remaining > 0 && !stop_requested) {
        if (restart_requested) {
            restart_requested = 0;
            if (process_restart_request(duration, &remaining,
                                        &last_restart_seq) < 0)
                fprintf(stderr, "Pemrosesan restart TX_LOW gagal.\n");
        }

        if (stop_requested)
            break;

        {
            int wait_result = wait_for_signal_or_tick();

            if (wait_result < 0) {
                perror("Gagal menunggu timer/sinyal TX_LOW");
                exit_status = 1;
                stop_requested = 1;
                break;
            }

            if (wait_result == 0 && remaining > 0)
                remaining--;
        }
    }

    int clear_result = clear_break_and_remove_ready(fd);

    if (clear_result < 0) {
        perror("CRITICAL: gagal mengembalikan TX ke kondisi normal");
        fprintf(stderr,
                "READY file dipertahankan sebagai penanda STOP gagal.\n");
        exit_status = 1;
    }
    else {
        printf("TXD kembali ke kondisi idle.\n");
        fflush(stdout);
    }

    if (close(fd) < 0) {
        perror("Gagal menutup port serial");
        exit_status = 1;
    }

    /*
     * Jika clear BREAK gagal, READY sengaja dipertahankan.
     * stop_tx_low akan menolak menganggap kondisi ini aman.
     */
    remove_pid_file();

    return exit_status;
}