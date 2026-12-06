
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <errno.h>

#define SOCKET_FILE "/tmp/paymentd.sock"
#define BUFFER_SIZE 512

int main(int argc, char *argv[])
{
    if (argc < 2 || argc > 4) {
        fprintf(stderr,
                "Penggunaan:\n"
                "  %s PING\n"
                "  %s STATUS\n"
                "  %s START IP MAC\n",
                argv[0], argv[0], argv[0]);
        return 1;
    }

    if (strcmp(argv[1], "PING") != 0 &&
        strcmp(argv[1], "STATUS") != 0 &&
        strcmp(argv[1], "START") != 0) {
        fprintf(stderr, "Perintah tidak dikenal\n");
        return 1;
    }

    if (strcmp(argv[1], "START") == 0 && argc != 4) {
        fprintf(stderr, "START membutuhkan IP dan MAC\n");
        return 1;
    }

    if (strcmp(argv[1], "START") != 0 && argc != 2) {
        fprintf(stderr, "Argumen tidak sesuai\n");
        return 1;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);

    if (fd < 0) {
        perror("Gagal membuat socket");
        return 1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));

    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path),
             "%s", SOCKET_FILE);

    if (connect(fd, (struct sockaddr *)&addr,
                sizeof(addr)) < 0) {
        perror("Gagal terhubung ke Paymentd");
        close(fd);
        return 1;
    }

    char request[128];

    if (strcmp(argv[1], "START") == 0) {
        snprintf(request, sizeof(request),
                 "START %s %s\n", argv[2], argv[3]);
    } else {
        snprintf(request, sizeof(request), "%s\n", argv[1]);
    }

    if (write(fd, request, strlen(request)) < 0) {
        perror("Gagal mengirim perintah");
        close(fd);
        return 1;
    }

    char response[512];

    ssize_t n = read(fd, response, sizeof(response) - 1);

    if (n <= 0) {
        perror("Gagal membaca respons");
        close(fd);
        return 1;
    }

    response[n] = '\0';
    printf("%s", response);

    close(fd);
    return 0;
}
