#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <termios.h>
#include <poll.h>
#include <time.h>
#include <string.h>

#define PORT "/dev/ttyUSB0"
#define JEDA_MS 400

long long waktu_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int main(void)
{
    int fd = open(PORT, O_RDONLY | O_NOCTTY);

    if (fd < 0) {
        perror("Gagal membuka serial");
        return 1;
    }

    struct termios tty;

    if (tcgetattr(fd, &tty) != 0) {
        perror("tcgetattr");
        close(fd);
        return 1;
    }

    cfmakeraw(&tty);
    cfsetispeed(&tty, B1200);
    cfsetospeed(&tty, B1200);

    tty.c_cflag |= CLOCAL | CREAD;
    tty.c_cflag &= ~CSTOPB;
    tty.c_cflag &= ~PARENB;
    tty.c_cflag = (tty.c_cflag & ~CSIZE) | CS8;
    tty.c_cc[VMIN] = 1;
    tty.c_cc[VTIME] = 0;

    if (tcsetattr(fd, TCSANOW, &tty) != 0) {
        perror("tcsetattr");
        close(fd);
        return 1;
    }

    tcflush(fd, TCIFLUSH);

    printf("================================\n");
    printf("     PEMBACA KOIN PL2303\n");
    printf("================================\n");
    printf("Sistem siap menerima koin...\n\n");
    fflush(stdout);

    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;

    int pulsa = 0;
    int saldo = 0;
    long long terakhir = 0;

    while (1) {
        int hasil = poll(&pfd, 1, 50);

        if (hasil > 0 && (pfd.revents & POLLIN)) {
            unsigned char data;

            if (read(fd, &data, 1) == 1 && data == 0x00) {
                pulsa++;
                terakhir = waktu_ms();
            }
        }

        if (pulsa > 0 && waktu_ms() - terakhir >= JEDA_MS) {
            int nominal = 0;

            if (pulsa == 1 || pulsa == 2)
                nominal = 500;
            else if (pulsa == 3)
                nominal = 1000;

            if (nominal > 0) {
                saldo += nominal;

                printf("Koin masuk: Rp%d (%d pulsa)\n",
                       nominal, pulsa);
                printf("Total saldo: Rp%d\n\n", saldo);
            } else {
                printf("Pulsa tidak dikenal: %d\n\n", pulsa);
            }

            fflush(stdout);
            pulsa = 0;
        }
    }

    close(fd);
    return 0;
}
