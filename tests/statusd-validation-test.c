/*
 * Isolated tests for statusd state validation.
 * No router paths, sockets, or live payment services are used.
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/file.h>
#include <errno.h>

#define SOCKET_FILE "test-runtime/statusd.sock"
#define DAEMON_LOCK_FILE "test-runtime/statusd.lock"
#define STATE_FILE "test-runtime/status.json"
#define STATE_LOCK_FILE "test-runtime/status.lock"
#define PAYMENTD_READY_LOCK_FILE "test-runtime/paymentd-ready.lock"

#define main statusd_daemon_main
#include "../statusd.c"
#undef main

static int failures;

#define CHECK(condition, message) do { \
    if (!(condition)) { \
        fprintf(stderr, "FAIL: %s (line %d)\n", message, __LINE__); \
        failures++; \
    } else { \
        printf("PASS: %s\n", message); \
    } \
} while (0)

static PaymentState clean_state(void)
{
    PaymentState s;
    memset(&s, 0, sizeof(s));
    strcpy(s.owner_ip, "-");
    strcpy(s.owner_mac, "-");
    return s;
}

static int bind_test_socket(void)
{
    struct sockaddr_un addr;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strcpy(addr.sun_path, SOCKET_FILE);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}


static void test_paymentd_readiness_lock(void)
{
    int fd = open(PAYMENTD_READY_LOCK_FILE, O_CREAT | O_RDWR, 0600);
    CHECK(fd >= 0, "create isolated paymentd readiness lock fixture");
    if (fd < 0)
        return;
    CHECK(paymentd_is_ready() == 0,
          "statusd reports paymentd not ready when no daemon holds the readiness lock");
    CHECK(flock(fd, LOCK_EX | LOCK_NB) == 0,
          "simulate paymentd holding the readiness lock after recovery");
    CHECK(paymentd_is_ready() == 1,
          "statusd reports paymentd ready only while its readiness lock is held");
    flock(fd, LOCK_UN);
    close(fd);
    CHECK(paymentd_is_ready() == 0,
          "statusd returns to not-ready after paymentd releases the readiness lock");
}

static void test_busy_state_lock_fails_closed(void)
{
    static const char state_data[] =
        "{\"active\":0,\"balance\":500,\"last_event_id\":1,"
        "\"started_at\":0,\"expires_at\":0,\"coin_deadline\":0,"
        "\"owner_ip\":\"-\",\"owner_mac\":\"-\","
        "\"committed\":0,\"paid_amount\":0,\"committed_at\":0}\n";
    FILE *fp = fopen(STATE_FILE, "w");
    CHECK(fp != NULL, "create a valid state fixture for lock-timeout test");
    if (!fp)
        return;
    fputs(state_data, fp);
    fclose(fp);

    int lockfd = open(STATE_LOCK_FILE, O_CREAT | O_RDWR, 0600);
    CHECK(lockfd >= 0, "open isolated state lock fixture");
    if (lockfd < 0)
        return;
    CHECK(flock(lockfd, LOCK_EX) == 0,
          "hold exclusive state lock to simulate a delayed writer");

    PaymentState state;
    CHECK(read_state(&state) < 0,
          "statusd fails closed instead of waiting indefinitely for a busy state lock");

    flock(lockfd, LOCK_UN);
    close(lockfd);
    CHECK(read_state(&state) == 0 && state.balance == 500,
          "statusd resumes valid STATUS reads after the state lock is released");
}

static void test_statusd_single_instance_lock(void)
{
    int first = acquire_daemon_lock();
    CHECK(first >= 0,
          "first statusd instance acquires the process-wide daemon lock");
    int second = acquire_daemon_lock();
    CHECK(second < 0,
          "second statusd instance is rejected while first holds the lock");
    if (first >= 0)
        close(first);
    int third = acquire_daemon_lock();
    CHECK(third >= 0,
          "statusd daemon lock is released when its owner exits");
    if (third >= 0)
        close(third);
}

static void test_stale_socket_recovery(void)
{
    int stale = bind_test_socket();
    CHECK(stale >= 0, "create a stale Unix socket fixture");
    if (stale >= 0)
        close(stale);

    CHECK(setup_socket() == 0,
          "statusd removes an inactive stale socket and binds successfully");
    CHECK(socket_created && server_fd >= 0,
          "statusd owns the recovered socket after setup");
    if (server_fd >= 0)
        close(server_fd);
    server_fd = -1;
    if (socket_created)
        unlink(SOCKET_FILE);
    socket_created = 0;
}

static void test_live_socket_is_preserved(void)
{
    int live = bind_test_socket();
    CHECK(live >= 0, "create a live Unix socket fixture");
    if (live < 0)
        return;
    CHECK(listen(live, 1) == 0, "listen on the live socket fixture");
    CHECK(setup_socket() < 0,
          "statusd refuses to replace a socket with a live listener");
    struct stat st;
    CHECK(lstat(SOCKET_FILE, &st) == 0 && S_ISSOCK(st.st_mode),
          "active socket path remains intact after rejected startup");
    close(live);
    unlink(SOCKET_FILE);
}

static void test_non_socket_path_is_preserved(void)
{
    FILE *fp = fopen(SOCKET_FILE, "w");
    CHECK(fp != NULL, "create a regular-file collision at the socket path");
    if (!fp)
        return;
    fputs("DO NOT DELETE\\n", fp);
    fclose(fp);

    CHECK(setup_socket() < 0,
          "statusd refuses a regular file at the socket path");
    fp = fopen(SOCKET_FILE, "r");
    char value[32] = {0};
    int intact = fp && fgets(value, sizeof(value), fp) != NULL;
    if (fp)
        fclose(fp);
    CHECK(intact && strcmp(value, "DO NOT DELETE\\n") == 0,
          "statusd preserves a non-socket path instead of unlinking it");
    unlink(SOCKET_FILE);
}

int main(void)
{
    PaymentState s;
    mkdir("test-runtime", 0700);
    test_paymentd_readiness_lock();
    test_busy_state_lock_fails_closed();
    test_statusd_single_instance_lock();
    test_stale_socket_recovery();
    test_live_socket_is_preserved();
    test_non_socket_path_is_preserved();
    unlink(SOCKET_FILE);
    unlink(DAEMON_LOCK_FILE);
    unlink(STATE_FILE);
    unlink(STATE_LOCK_FILE);
    unlink(PAYMENTD_READY_LOCK_FILE);
    CHECK(read_state(&s) < 0,
          "missing payment state is reported unavailable, not zero balance");

    s = clean_state();
    CHECK(validate_state(&s, 11) == 0,
          "zero balance is valid");

    s = clean_state();
    s.balance = 500;
    CHECK(validate_state(&s, 11) == 0,
          "Rp500 balance is valid");

    s = clean_state();
    s.balance = 1000;
    CHECK(validate_state(&s, 11) == 0,
          "multiple Rp500 balance is valid");

    s = clean_state();
    s.balance = 750;
    CHECK(validate_state(&s, 11) < 0,
          "non-multiple Rp750 balance is rejected");

    s = clean_state();
    s.balance = -500;
    CHECK(validate_state(&s, 11) < 0,
          "negative balance is rejected");

    if (failures) {
        fprintf(stderr, "%d statusd test(s) failed.\n", failures);
        return 1;
    }
    printf("All statusd validation tests passed.\n");
    return 0;
}
