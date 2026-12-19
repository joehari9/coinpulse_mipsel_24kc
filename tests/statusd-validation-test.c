/*
 * Isolated tests for statusd state validation.
 * No router paths, sockets, or live payment services are used.
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#define STATE_FILE "test-runtime/status.json"
#define STATE_LOCK_FILE "test-runtime/status.lock"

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

int main(void)
{
    PaymentState s;
    mkdir("test-runtime", 0700);
    unlink(STATE_FILE);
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
