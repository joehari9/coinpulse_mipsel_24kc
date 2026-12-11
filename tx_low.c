#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/ioctl.h>
#include <unistd.h>

#ifndef TIOCSBRK
#define TIOCSBRK 0x5427
#endif

#ifndef TIOCCBRK
#define TIOCCBRK 0x5428
#endif

#define CONFIG_FILE "/etc/coinpulse/koin.conf"
#define PID_FILE "/var/run/tx_low.pid"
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

static int set_tx_break(int fd)
{
    return ioctl(fd, TIOCSBRK);
}

static int clear_tx_break(int fd)
{
    return ioctl(fd, TIOCCBRK);
}

static int process_is_tx_low(pid_t pid)
{
    char path[64];
    char target[256];
    char *name;
    ssize_t len;

    snprintf(path, sizeof(path), "/proc/%ld/exe", (long)pid);

    len = readlink(path, target, sizeof(target) - 1);
    if (len < 0)
        return 0;

    target[len] = '\0';

    name = strrchr(target, '/');
    name = name ? name + 1 : target;

    return strcmp(name, "tx_low") == 0;
}

static int read_pid(void)
{
    FILE *fp;
    long pid;
    char extra;

    fp = fopen(PID_FILE, "r");
    if (!fp)
        return -1;

    if (fscanf(fp, "%ld %c", &pid, &extra) != 1 ||
        pid <= 1 || pid > 2147483647L) {
        fclose(fp);
        return -1;
    }

    fclose(fp);
    return (int)pid;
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
                if (kill((pid_t)old_pid, SIGUSR1) == 0) {
                    fprintf(stderr,
                            "TX_LOW sudah aktif. Gunakan --restart "
                            "untuk mengulang timer.\n");
                    return -2;
                }

                if (errno != ESRCH) {
                    perror("Gagal memeriksa proses TX_LOW");
                    return -1;
                }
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

static void remove_pid_file(void)
{
    int pid = read_pid();

    if (pid == (int)getpid())
        unlink(PID_FILE);
}

static int restart_tx_low(void)
{
    int pid = read_pid();

    if (pid < 0) {
        fprintf(stderr, "TX_LOW belum aktif. Tidak ada timer untuk diulang.\n");
        return 1;
    }

    if (!process_is_tx_low((pid_t)pid)) {
        fprintf(stderr,
                "PID tidak cocok dengan proses tx_low. "
                "Tidak mengirim sinyal.\n");
        return 1;
    }

    if (kill((pid_t)pid, SIGUSR1) < 0) {
        perror("Gagal mengirim permintaan restart");
        return 1;
    }

    printf("Permintaan restart timer TX_LOW dikirim.\n");
    return 0;
}

static int stop_tx_low(void)
{
    int pid;
    int i;

    pid = read_pid();

    if (pid < 0) {
        fprintf(stderr, "Tidak ada PID TX_LOW yang valid. Periksa %s\n",
                PID_FILE);
        return 1;
    }

    if (!process_is_tx_low((pid_t)pid)) {
        fprintf(stderr,
                "PID tidak cocok dengan proses tx_low. "
                "Tidak mengirim sinyal.\n");
        return 1;
    }

    if (kill((pid_t)pid, SIGTERM) < 0) {
        perror("Gagal mengirim SIGTERM");
        return 1;
    }

    printf("Perintah penghentian TX_LOW dikirim.\n");
    fflush(stdout);

    for (i = 0; i < 5; i++) {
        sleep(1);

        if (access(PID_FILE, F_OK) < 0) {
            printf("Proses TX_LOW sudah berhenti.\n");
            return 0;
        }
    }

    fprintf(stderr,
            "TX_LOW belum mengonfirmasi penghentian dalam 5 detik.\n");

    return 1;
}

int main(int argc, char *argv[])
{
    char device[MAX_PORT];
    int duration = 0;
    int fd;
    int remaining;
    int exit_status = 0;
    int pid_result;
    sigset_t block_set;
    sigset_t old_set;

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

    if (argc != 1) {
        fprintf(stderr,
                "Penggunaan: %s [--check | --restart | --stop]\n",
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

    pid_result = create_pid_file();

    if (pid_result == -2)
        return 1;

    if (pid_result < 0) {
        fprintf(stderr, "Gagal membuat PID file. Periksa %s\n",
                PID_FILE);
        return 1;
    }

    fd = open(device, O_RDWR | O_NOCTTY | O_NONBLOCK);

    if (fd < 0) {
        perror("Gagal membuka port serial");
        remove_pid_file();
        return 1;
    }

    sigemptyset(&block_set);
    sigaddset(&block_set, SIGINT);
    sigaddset(&block_set, SIGTERM);

    if (sigprocmask(SIG_BLOCK, &block_set, &old_set) < 0) {
        perror("Gagal memblokir sinyal sementara");
        close(fd);
        remove_pid_file();
        return 1;
    }

    if (stop_requested) {
        sigprocmask(SIG_SETMASK, &old_set, NULL);
        close(fd);
        remove_pid_file();
        return 0;
    }

    if (set_tx_break(fd) < 0) {
        perror("Gagal mengaktifkan TX BREAK");
        sigprocmask(SIG_SETMASK, &old_set, NULL);
        close(fd);
        remove_pid_file();
        return 1;
    }

    if (sigprocmask(SIG_SETMASK, &old_set, NULL) < 0) {
        perror("Gagal memulihkan signal mask");
        exit_status = 1;
        stop_requested = 1;
    }

    printf("TXD LOW pada %s selama %d detik.\n",
           device, duration);
    fflush(stdout);

    remaining = duration;

    while (remaining > 0 && !stop_requested) {
        if (restart_requested) {
            restart_requested = 0;
            remaining = duration;
        }

        if (stop_requested)
            break;

        remaining = sleep(remaining);

        if (restart_requested) {
            restart_requested = 0;
            remaining = duration;

            printf("Timer TX_LOW dimulai ulang: %d detik.\n",
                   duration);
            fflush(stdout);
        }
    }

    if (clear_tx_break(fd) < 0) {
        perror("Gagal mengembalikan TX ke kondisi normal");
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

    remove_pid_file();

    return exit_status;
}
