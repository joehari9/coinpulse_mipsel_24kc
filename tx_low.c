#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#ifndef TIOCSBRK
#define TIOCSBRK 0x5427
#endif

#ifndef TIOCCBRK
#define TIOCCBRK 0x5428
#endif

static volatile int serial_fd = -1;
static volatile sig_atomic_t keep_running = 1;

static void clear_break(int fd) {
    if (fd >= 0) {
        ioctl(fd, TIOCCBRK);
    }
}

static void handle_signal(int sig) {
    (void)sig;
    keep_running = 0;
    clear_break(serial_fd);
}

int main(int argc, char *argv[]) {
    const char *dev = (argc > 1) ? argv[1] : "/dev/ttyUSB0";
    int duration = (argc > 2) ? atoi(argv[2]) : 60;

    if (duration <= 0) {
        fprintf(stderr, "Durasi harus lebih dari 0 detik.\n");
        return 1;
    }

    struct sigaction sa;
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    int fd = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        perror("Gagal membuka port serial");
        return 1;
    }
    serial_fd = fd;

    /* Atur ke mode raw agar tidak ada interferensi karakter */
    struct termios tty;
    if (tcgetattr(fd, &tty) == 0) {
        cfmakeraw(&tty);
        tcsetattr(fd, TCSANOW, &tty);
    }

    /* Tarik pin TX ke LOW (start break) */
    if (ioctl(fd, TIOCSBRK) < 0) {
        perror("Gagal mengaktifkan TIOCSBRK");
        close(fd);
        return 1;
    }

    printf("TX pada %s ditarik ke LOW selama %d detik...\n", dev, duration);
    fflush(stdout);

    int elapsed = 0;
    while (keep_running && elapsed < duration) {
        sleep(1);
        elapsed++;
    }

    /* Kembalikan pin TX ke normal (clear break / HIGH) */
    clear_break(fd);
    close(fd);
    serial_fd = -1;

    printf("Selesai, TX kembali normal.\n");
    return 0;
}
