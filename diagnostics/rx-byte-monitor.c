#define _DEFAULT_SOURCE
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <termios.h>
#include <poll.h>
#include <time.h>
#include <errno.h>
#include <string.h>

#ifndef BAUD
#define BAUD B1200
#endif
#ifndef BAUD_LABEL
#define BAUD_LABEL "1200"
#endif

static long long now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

int main(int argc, char **argv)
{
    const char *port = argc > 1 ? argv[1] : "/dev/ttyUSB0";
    int fd = open(port, O_RDONLY | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        fprintf(stderr, "open %s: %s\n", port, strerror(errno));
        return 1;
    }

    struct termios tio;
    if (tcgetattr(fd, &tio) < 0) {
        fprintf(stderr, "tcgetattr: %s\n", strerror(errno));
        close(fd);
        return 1;
    }

    cfmakeraw(&tio);
    tio.c_cflag &= ~(PARENB | CSTOPB | CSIZE);
#ifdef CRTSCTS
    tio.c_cflag &= ~CRTSCTS;
#endif
    tio.c_cflag |= CS8 | CLOCAL | CREAD;
    tio.c_iflag &= ~(IXON | IXOFF | IXANY);
    if (cfsetispeed(&tio, BAUD) < 0 || cfsetospeed(&tio, BAUD) < 0) {
        perror("cfsetspeed");
        close(fd);
        return 1;
    }
    if (tcsetattr(fd, TCSANOW, &tio) < 0) {
        perror("tcsetattr");
        close(fd);
        return 1;
    }
    tcflush(fd, TCIFLUSH);

    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;

    unsigned char buf[64];
    long long start = now_ms();
    unsigned long long count = 0;

    printf("RX BYTE MONITOR - %s baud - READ ONLY\n", BAUD_LABEL);
    printf("Port: %s | 8N1 | TX tidak digunakan | Ctrl-C untuk berhenti\n", port);
    printf("Waktu(ms) | HEX | DEC | Total\n");
    fflush(stdout);

    for (;;) {
        int pr = poll(&pfd, 1, 1000);
        if (pr < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }
        if (pr == 0) continue;

        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            fprintf(stderr, "poll status error: 0x%x\n", pfd.revents);
            break;
        }
        if (pfd.revents & POLLIN) {
            ssize_t n = read(fd, buf, sizeof(buf));
            if (n < 0) {
                if (errno == EAGAIN || errno == EINTR) continue;
                perror("read");
                break;
            }
            if (n == 0) {
                puts("Tidak ada data (read=0)");
                continue;
            }
            long long t = now_ms() - start;
            for (ssize_t i = 0; i < n; ++i) {
                ++count;
                printf("%lld | 0x%02X | %u | %llu\n",
                       t, buf[i], (unsigned)buf[i], count);
            }
            fflush(stdout);
        }
    }

    close(fd);
    return 0;
}

/* Build trigger: RX diagnostic source for BL401/PL2303. */
