
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#ifndef TIOCSBRK
#define TIOCSBRK 0x5427
#endif

#ifndef TIOCCBRK
#define TIOCCBRK 0x5428
#endif

#define CONFIG_FILE "/etc/coinpulse/koin.conf"
#define MAX_DURATION 86400
#define MAX_LINE 256
#define MAX_PORT 128

static volatile sig_atomic_t stop_requested = 0;

static void handle_signal(int sig)
{
    (void)sig;
    stop_requested = 1;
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

int main(int argc, char *argv[])
{
    char device[MAX_PORT];
    int duration = 0;
    int fd;
    int remaining;
    int exit_status = 0;

    if (argc == 2 && strcmp(argv[1], "--check") == 0) {
        if (read_config(device, sizeof(device), &duration) < 0) {
            fprintf(stderr,
                    "Gagal membaca PORT atau TX_LOW_DURATION dari %s\n",
                    CONFIG_FILE);
            return 1;
        }

        printf("PORT=%s\n", device);
        printf("TX_LOW_DURATION=%d\n", duration);
        printf("Konfigurasi valid.\n");
        return 0;
    }

    if (argc != 1) {
        fprintf(stderr, "Penggunaan: %s [--check]\n", argv[0]);
        return 1;
    }

    if (read_config(device, sizeof(device), &duration) < 0) {
        fprintf(stderr,
                "Gagal membaca PORT atau TX_LOW_DURATION dari %s\n",
                CONFIG_FILE);
        return 1;
    }

    if (install_signal_handlers() < 0) {
        perror("Gagal memasang signal handler");
        return 1;
    }

    fd = open(device, O_RDWR | O_NOCTTY | O_NONBLOCK);

    if (fd < 0) {
        perror("Gagal membuka port serial");
        return 1;
    }

    if (set_tx_break(fd) < 0) {
        perror("Gagal mengaktifkan TX BREAK");
        close(fd);
        return 1;
    }

    printf("TXD LOW pada %s selama %d detik.\n",
           device, duration);
    fflush(stdout);

    remaining = duration;

    while (remaining > 0 && !stop_requested)
        remaining = sleep(remaining);

    if (clear_tx_break(fd) < 0) {
        perror("Gagal mengembalikan TX ke kondisi normal");
        exit_status = 1;
    } else {
        printf("TXD kembali ke kondisi idle.\n");
    }

    if (close(fd) < 0) {
        perror("Gagal menutup port serial");
        exit_status = 1;
    }

    return exit_status;
}
