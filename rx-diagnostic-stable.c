#define _DEFAULT_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t running = 1;
static void stop_now(int sig) { (void)sig; running = 0; }

static long long ms_now(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) != 0) return -1;
    return (long long)t.tv_sec * 1000LL + t.tv_nsec / 1000000LL;
}

int main(int argc, char **argv) {
    const char *port = argc > 1 ? argv[1] : "/dev/ttyUSB0";
    int baud = argc > 2 ? atoi(argv[2]) : 1200;
    speed_t speed = (baud == 1200) ? B1200 :
                    (baud == 2400) ? B2400 :
                    (baud == 4800) ? B4800 :
                    (baud == 9600) ? B9600 : 0;
    if (!speed) {
        fprintf(stderr, "Baud tidak didukung. Gunakan 1200/2400/4800/9600.\n");
        return 2;
    }

    signal(SIGINT, stop_now);
    signal(SIGTERM, stop_now);

    int fd = open(port, O_RDONLY | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) { perror("open serial"); return 1; }

    struct termios tio;
    if (tcgetattr(fd, &tio) != 0) { perror("tcgetattr"); close(fd); return 1; }
    cfmakeraw(&tio);
    cfsetispeed(&tio, speed);
    cfsetospeed(&tio, speed);
    tio.c_cflag |= CLOCAL | CREAD;
    tio.c_cflag &= ~(CSTOPB | PARENB);
    tio.c_cflag = (tio.c_cflag & ~CSIZE) | CS8;
    tio.c_cc[VMIN] = 0;
    tio.c_cc[VTIME] = 0;
    if (tcsetattr(fd, TCSANOW, &tio) != 0) {
        perror("tcsetattr"); close(fd); return 1;
    }

    printf("RX DIAGNOSTIC STABILIZED - tidak membuat transaksi/saldo/event\n");
    printf("Port=%s Baud=%d 8N1. Tunggu 3 detik, bersihkan buffer RX, lalu pantau.\n", port, baud);
    fflush(stdout);

    for (int i = 3; i > 0 && running; --i) {
        printf("Mulai pantau dalam %d...\n", i);
        fflush(stdout);
        sleep(1);
    }
    if (!running) { close(fd); puts("RX diagnostic stopped."); return 0; }

    if (tcflush(fd, TCIFLUSH) != 0) {
        perror("tcflush RX"); close(fd); return 1;
    }

    long long start = ms_now();
    printf("Buffer RX dibersihkan. Mulai pemantauan. Ctrl-C untuk berhenti.\n");
    printf("Waktu relatif sejak pemantauan (ms) | byte HEX | desimal\n");
    fflush(stdout);

    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    while (running) {
        int r = poll(&pfd, 1, 250);
        if (r < 0) {
            if (errno == EINTR) continue;
            perror("poll"); break;
        }
        if (r == 0) continue;
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            fprintf(stderr, "Serial error/hangup: revents=0x%x\n", pfd.revents);
            break;
        }
        if (pfd.revents & POLLIN) {
            unsigned char buf[128];
            ssize_t n = read(fd, buf, sizeof(buf));
            if (n < 0) {
                if (errno == EAGAIN || errno == EINTR) continue;
                perror("read"); break;
            }
            long long t = ms_now() - start;
            for (ssize_t i = 0; i < n; i++)
                printf("%lld | 0x%02X | %u\n", t, buf[i], (unsigned)buf[i]);
            fflush(stdout);
        }
    }
    close(fd);
    puts("RX diagnostic stopped.");
    return 0;
}
