
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <errno.h>

#define STATUS_SOCKET_FILE  "/tmp/paymentd.sock"
#define CONTROL_SOCKET_FILE "/tmp/payment-control.sock"
#define BUFFER_SIZE 512

int main(int argc, char *argv[])
{
    if (argc < 2 || argc > 4) {
        fprintf(stderr,
                "Penggunaan:\n"
                "  %s PING\n"
                "  %s STATUS\n"
                "  %s START IP MAC\n"
                "  %s COMMIT IP MAC\n"
                "  %s ACK IP MAC\n"
                "  %s CANCEL IP MAC\n",
                argv[0], argv[0], argv[0],
                argv[0], argv[0], argv[0]);
        return 1;
    }

    int has_identity =
        strcmp(argv[1], "START") == 0 ||
        strcmp(argv[1], "COMMIT") == 0 ||
        strcmp(argv[1], "ACK") == 0 ||
        strcmp(argv[1], "CANCEL") == 0;

    if (strcmp(argv[1], "PING") != 0 &&
        strcmp(argv[1], "STATUS") != 0 &&
        !has_identity) {
        fprintf(stderr, "Perintah tidak dikenal\n");
        return 1;
    }

    if (has_identity && argc != 4) {
        fprintf(stderr,
                "%s membutuhkan IP dan MAC\n",
                argv[1]);
        return 1;
    }

    if (!has_identity && argc != 2) {
        fprintf(stderr, "Argumen tidak sesuai\n");
        return 1;
    }

    const char *socket_file =
        strcmp(argv[1], "STATUS") == 0
            ? STATUS_SOCKET_FILE
            : CONTROL_SOCKET_FILE;

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);

    if (fd < 0) {
        perror("Gagal membuat socket");
        return 1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));

    addr.sun_family = AF_UNIX;

    if (snprintf(addr.sun_path, sizeof(addr.sun_path),
                 "%s", socket_file) >=
        (int)sizeof(addr.sun_path)) {
        fprintf(stderr, "Path socket terlalu panjang\n");
        close(fd);
        return 1;
    }

    if (connect(fd, (struct sockaddr *)&addr,
                sizeof(addr)) < 0) {
        perror("Gagal terhubung ke Paymentd");
        close(fd);
        return 1;
    }

    char request[128];

    int len;

    if (has_identity) {
        len = snprintf(request, sizeof(request),
                       "%s %s %s\n",
                       argv[1], argv[2], argv[3]);
    } else {
        len = snprintf(request, sizeof(request),
                       "%s\n", argv[1]);
    }

    if (len < 0 || len >= (int)sizeof(request)) {
        fprintf(stderr, "Perintah terlalu panjang\n");
        close(fd);
        return 1;
    }

    size_t sent = 0;

    while (sent < (size_t)len) {
        ssize_t n = write(fd, request + sent,
                          (size_t)len - sent);

        if (n < 0) {
            if (errno == EINTR)
                continue;

            perror("Gagal mengirim perintah");
            close(fd);
            return 1;
        }

        if (n == 0) {
            fprintf(stderr, "Pengiriman terhenti\n");
            close(fd);
            return 1;
        }

        sent += (size_t)n;
    }

    char response[BUFFER_SIZE];
    size_t received = 0;

    while (received < sizeof(response) - 1) {
        ssize_t n = read(fd,
                         response + received,
                         sizeof(response) - 1 - received);

        if (n < 0) {
            if (errno == EINTR)
                continue;

            perror("Gagal membaca respons");
            close(fd);
            return 1;
        }

        if (n == 0)
            break;

        received += (size_t)n;

        if (memchr(response, '\n', received) != NULL)
            break;
    }

    if (received == 0) {
        fprintf(stderr, "Respons kosong dari Paymentd\n");
        close(fd);
        return 1;
    }

    response[received] = '\0';
    printf("%s", response);

    close(fd);
    return 0;
}
