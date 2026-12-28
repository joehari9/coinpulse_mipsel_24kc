/*
 * Isolated host-side tests for paymentd persistence and event recovery.
 * No router paths, serial hardware, or live payment service are used.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/stat.h>

static int test_worker_ready;
static int test_fail_tx_low_stop;
static int test_fail_rename;
static int test_fail_pending_unlink;
static int test_fail_directory_fsync;
static int test_fail_directory_fsync_after;
static int test_fail_file_fsync;
static int test_start_for_calls;
static long long test_last_start_for_seconds;

static int paymentd_test_system(const char *command);
static int paymentd_test_rename(const char *oldpath, const char *newpath);
static int paymentd_test_unlink(const char *path);
static int paymentd_test_fsync(int fd);

#define SOCKET_FILE "test-runtime/payment-control.sock"
#define DAEMON_LOCK_FILE "test-runtime/paymentd.lock"
#define PAYMENTD_READY_LOCK_FILE "test-runtime/paymentd-ready.lock"
#define BAD_FILE "test-runtime/coin-events.bad"
#define EVENT_FILE "test-runtime/coin-events.log"
#define PENDING_FILE "test-runtime/coin-events.pending"
#define INTENT_FILE "test-runtime/coin-event.intent"
#define INTENT_TEMP_FILE "test-runtime/coin-event.intent.tmp"
#define LOCK_FILE "test-runtime/coin-events.lock"
#define STATE_FILE "test-runtime/payment-session.json"
#define STATE_GUARD_FILE "test-runtime/payment-state.guard"
#define STATE_LOCK_FILE "test-runtime/payment-state.lock"
#define SEQ_FILE "test-runtime/coin-event-seq"
#define CONFIG_FILE "test-runtime/koin.conf"
#define TX_LOW_START "fake-tx-low-start"
#define TX_LOW_RESTART "fake-tx-low-restart"
#define TX_LOW_STOP "fake-tx-low-stop"
#define system paymentd_test_system
#define rename paymentd_test_rename
#define unlink paymentd_test_unlink
#define fsync paymentd_test_fsync
#define main paymentd_daemon_main
#include "../paymentd.c"
#undef main
#undef unlink
#undef fsync
#undef rename
#undef system

static int failures;

static void write_text(const char *path, const char *text);

#define CHECK(condition, message) do { \
    if (!(condition)) { \
        fprintf(stderr, "FAIL: %s (line %d)\n", message, __LINE__); \
        failures++; \
    } else { \
        printf("PASS: %s\n", message); \
    } \
} while (0)

static int paymentd_test_system(const char *command)
{
    if (strstr(command, "--status"))
        return test_worker_ready ? 0 : 256;

    if (strstr(command, "--stop") ||
        strcmp(command, TX_LOW_STOP) == 0) {
        if (test_fail_tx_low_stop) {
            test_fail_tx_low_stop = 0;
            return 256;
        }
        test_worker_ready = 0;
        return 0;
    }

    if (strstr(command, "--start-for")) {
        const char *arg = strstr(command, "--start-for");
        long long seconds = 0;
        if (arg && sscanf(arg, "--start-for %lld", &seconds) == 1) {
            test_start_for_calls++;
            test_last_start_for_seconds = seconds;
        }
        test_worker_ready = 1;
        return 0;
    }

    if (strstr(command, "--restart") ||
        strcmp(command, TX_LOW_START) == 0 ||
        strcmp(command, TX_LOW_RESTART) == 0) {
        test_worker_ready = 1;
        return 0;
    }

    return 0;
}

static int paymentd_test_rename(const char *oldpath, const char *newpath)
{
    if (test_fail_rename) {
        test_fail_rename = 0;
        errno = EIO;
        return -1;
    }
    return rename(oldpath, newpath);
}

static int paymentd_test_unlink(const char *path)
{
    if (test_fail_pending_unlink &&
        strcmp(path, PENDING_FILE) == 0) {
        test_fail_pending_unlink = 0;
        errno = EACCES;
        return -1;
    }
    return unlink(path);
}

static int paymentd_test_fsync(int fd)
{
    struct stat st;

    if (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode) &&
        test_fail_directory_fsync_after > 0) {
        test_fail_directory_fsync_after--;
        if (test_fail_directory_fsync_after == 0) {
            errno = EIO;
            return -1;
        }
    }
    if (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode) &&
        test_fail_directory_fsync) {
        test_fail_directory_fsync = 0;
        errno = EIO;
        return -1;
    }

    if (fstat(fd, &st) == 0 && !S_ISDIR(st.st_mode) &&
        test_fail_file_fsync) {
        test_fail_file_fsync = 0;
        errno = EIO;
        return -1;
    }

    return fsync(fd);
}

static void remove_if_present(const char *path)
{
    if (unlink(path) < 0 && errno != ENOENT) {
        perror(path);
        exit(2);
    }
}

static void reset_runtime(void)
{
    mkdir("test-runtime", 0700);
    remove_if_present(BAD_FILE);
    remove_if_present(EVENT_FILE);
    remove_if_present(PENDING_FILE);
    remove_if_present(INTENT_FILE);
    remove_if_present(INTENT_TEMP_FILE);
    remove_if_present(STATE_FILE);
    remove_if_present(STATE_GUARD_FILE);
    remove_if_present("test-runtime/payment-session.json.tmp");
    remove_if_present("test-runtime/state-temp-target");
    remove_if_present("test-runtime/state-file-target");
    remove_if_present("test-runtime/sequence-target");
    remove_if_present("test-runtime/bad-target");
    remove_if_present("test-runtime/pending-target");
    remove_if_present("test-runtime/event-target");
    remove_if_present(LOCK_FILE);
    remove_if_present(STATE_LOCK_FILE);
    remove_if_present(DAEMON_LOCK_FILE);
    remove_if_present(PAYMENTD_READY_LOCK_FILE);
    remove_if_present(SEQ_FILE);
    write_text(SEQ_FILE, "0\n");
    write_text(STATE_GUARD_FILE, "OPEN____");
    test_worker_ready = 1;
    test_fail_tx_low_stop = 0;
    test_fail_rename = 0;
    test_fail_pending_unlink = 0;
    test_fail_directory_fsync = 0;
    test_fail_directory_fsync_after = 0;
    test_fail_file_fsync = 0;
    test_start_for_calls = 0;
    test_last_start_for_seconds = 0;
    tx_low_reconciled_event_id = 0;
    tx_low_reconciled_valid = 0;
    coin_window_duration = 60;

    /* Each isolated test starts from an explicitly provisioned empty state. */
    PaymentState initial;
    memset(&initial, 0, sizeof(initial));
    snprintf(initial.owner_ip, sizeof(initial.owner_ip), "-");
    snprintf(initial.owner_mac, sizeof(initial.owner_mac), "-");
    if (save_state(&initial) < 0) {
        perror("provision test state");
        exit(2);
    }
}

static void write_text(const char *path, const char *text)
{
    FILE *fp = fopen(path, "w");
    if (!fp) {
        perror(path);
        exit(2);
    }
    if (fputs(text, fp) == EOF || fclose(fp) != 0) {
        perror("write_text");
        exit(2);
    }
}

static int exists(const char *path)
{
    return access(path, F_OK) == 0;
}

static PaymentState active_fixture(void)
{
    PaymentState state;
    long long now = (long long)time(NULL);
    memset(&state, 0, sizeof(state));
    state.active = 1;
    state.started_at = now - 10;
    state.coin_deadline = now + 50;
    snprintf(state.owner_ip, sizeof(state.owner_ip), "192.0.2.10");
    snprintf(state.owner_mac, sizeof(state.owner_mac), "02:00:00:00:00:10");
    return state;
}

static void write_event(unsigned long long id, long long timestamp,
                        long long nominal)
{
    char line[160];
    snprintf(line, sizeof(line),
             "{\"id\":%llu,\"time\":%lld,\"nominal\":%lld,\"pulsa\":1}\n",
             id, timestamp, nominal);
    write_text(PENDING_FILE, line);
    char sequence[64];
    snprintf(sequence, sizeof(sequence), "%llu\n", id);
    write_text(SEQ_FILE, sequence);
}


static void test_socket_path_rejects_unsafe_objects(void)
{
    const char *target = "test-runtime/socket-target";
    struct stat st;

    remove_if_present(SOCKET_FILE);
    remove_if_present(target);
    write_text(target, "KEEP\\n");
    CHECK(symlink("socket-target", SOCKET_FILE) == 0,
          "prepare symlink at the control socket path");
    CHECK(remove_stale_socket_path() < 0,
          "stale socket cleanup refuses a symlink");
    CHECK(lstat(SOCKET_FILE, &st) == 0 && S_ISLNK(st.st_mode),
          "socket cleanup preserves rejected symlink");
    FILE *fp = fopen(target, "r");
    char value[32] = {0};
    int unchanged = fp && fgets(value, sizeof(value), fp) &&
                    strcmp(value, "KEEP\\n") == 0;
    if (fp) fclose(fp);
    CHECK(unchanged, "socket cleanup does not modify symlink target");
    remove_if_present(SOCKET_FILE);

    write_text(SOCKET_FILE, "KEEP\\n");
    CHECK(remove_stale_socket_path() < 0,
          "stale socket cleanup refuses a regular file");
    CHECK(exists(SOCKET_FILE),
          "socket cleanup preserves an unexpected regular file");
    remove_if_present(SOCKET_FILE);
    remove_if_present(target);
}

static void test_socket_cleanup_requires_owned_inode(void)
{
    struct sockaddr_un addr;
    struct stat st;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd >= 0, "create socket descriptor for owned-inode cleanup test");
    if (fd < 0)
        return;

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", SOCKET_FILE);
    remove_if_present(SOCKET_FILE);
    CHECK(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0,
          "bind owned socket fixture");
    CHECK(capture_owned_socket_path() == 0,
          "capture filesystem inode of the newly bound socket");

    CHECK(unlink(SOCKET_FILE) == 0,
          "simulate socket pathname being replaced after bind");
    write_text(SOCKET_FILE, "KEEP\\n");
    CHECK(remove_owned_socket_path() < 0,
          "owned-socket cleanup refuses a replaced pathname");
    CHECK(lstat(SOCKET_FILE, &st) == 0 && S_ISREG(st.st_mode),
          "owned-socket cleanup preserves replacement regular file");

    remove_if_present(SOCKET_FILE);
    close(fd);

    /* A bound Unix socket descriptor cannot be rebound after unlink. */
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd >= 0, "create fresh socket descriptor for owned cleanup");
    if (fd < 0)
        return;
    CHECK(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0,
          "bind fresh owned socket fixture after removing replacement");
    CHECK(capture_owned_socket_path() == 0,
          "capture filesystem inode of the fresh socket");
    CHECK(remove_owned_socket_path() == 0,
          "owned-socket cleanup removes the exact socket inode it owns");
    CHECK(lstat(SOCKET_FILE, &st) < 0 && errno == ENOENT,
          "owned socket pathname is absent after safe cleanup");
    close(fd);
}

static void test_lock_file_rejects_unsafe_objects(void)
{
    const char *path = "test-runtime/lock-path";
    const char *target = "test-runtime/lock-target";
    struct stat st;

    remove_if_present(path);
    remove_if_present(target);
    write_text(target, "KEEP\\n");
    CHECK(symlink("lock-target", path) == 0,
          "prepare symlink at a persistent lock path");
    CHECK(open_lock_file(path) < 0,
          "lock-file opener refuses symlinks");
    CHECK(lstat(path, &st) == 0 && S_ISLNK(st.st_mode),
          "lock-file opener preserves rejected symlink");
    FILE *fp = fopen(target, "r");
    char value[32] = {0};
    int unchanged = fp && fgets(value, sizeof(value), fp) &&
                    strcmp(value, "KEEP\\n") == 0;
    if (fp) fclose(fp);
    CHECK(unchanged, "lock-file opener does not modify symlink target");
    unlink(path);

    CHECK(mkdir(path, 0700) == 0,
          "prepare directory at a persistent lock path");
    CHECK(open_lock_file(path) < 0,
          "lock-file opener refuses directories");
    CHECK(rmdir(path) == 0,
          "remove isolated lock-path directory");
    unlink(target);
}

static void test_guard_blocks_worker_activation(void)
{
    PaymentState state = active_fixture();
    CHECK(save_state(&state) == 0,
          "prepare active state before closing persistent guard");
    write_text(STATE_GUARD_FILE, "BLOCKED_");

    test_worker_ready = 0;
    CHECK(tx_low_control(TX_LOW_START) < 0 && !test_worker_ready,
          "closed state guard blocks direct TX_LOW start");
    CHECK(tx_low_control(TX_LOW_RESTART) < 0 && !test_worker_ready,
          "closed state guard blocks TX_LOW restart");
    CHECK(tx_low_control(TX_LOW_BIN " --start-for 30 >/dev/null 2>&1 &") < 0 &&
          !test_worker_ready,
          "closed state guard blocks deadline-based TX_LOW recovery");
    CHECK(tx_low_control(TX_LOW_STOP) == 0,
          "closed state guard still permits TX_LOW stop");

    remove_if_present(STATE_GUARD_FILE);
    test_worker_ready = 0;
    CHECK(tx_low_control(TX_LOW_START) < 0 && !test_worker_ready,
          "missing state guard blocks TX_LOW activation");

    write_text(STATE_GUARD_FILE, "UNKNOWN_");
    CHECK(tx_low_control(TX_LOW_RESTART) < 0 && !test_worker_ready,
          "malformed state guard blocks TX_LOW activation");

    CHECK(tx_low_control(TX_LOW_STOP) == 0,
          "TX_LOW stop remains permitted with a missing or malformed guard");
}

static void test_uncertain_state_sync_keeps_worker_blocked(void)
{
    PaymentState state = active_fixture();
    CHECK(save_state(&state) == 0,
          "prepare active state for guarded directory-sync failure");

    state.balance = 500;
    test_fail_directory_fsync = 1;
    CHECK(save_state(&state) == -2,
          "directory-sync uncertainty returns the fail-closed result");
    CHECK(!state_guard_is_open(),
          "directory-sync uncertainty leaves persistent guard closed");

    test_worker_ready = 0;
    CHECK(tx_low_control(TX_LOW_START) < 0 && !test_worker_ready,
          "uncertain state cannot reactivate TX_LOW");
    CHECK(state_guard_reconcile() == 0 && state_guard_is_open(),
          "successful later directory sync safely reconciles the guard");
}


static void test_interrupted_state_temp_recovery(void)
{
    PaymentState state = active_fixture();
    PaymentState loaded;
    const char *temp = "test-runtime/payment-session.json.tmp";

    CHECK(save_state(&state) == 0,
          "prepare baseline state before interrupted temporary-file recovery");
    write_text(temp, "partial");
    write_text(STATE_GUARD_FILE, "BLOCKED_");

    CHECK(state_guard_reconcile() == 0 && state_guard_is_open(),
          "recovery reconciles a BLOCKED guard after an interrupted pre-rename write");
    CHECK(!exists(temp),
          "recovery removes the stale regular state temp file");
    state.balance = 500;
    CHECK(save_state(&state) == 0,
          "state persistence works again after stale temp recovery");
    CHECK(load_state(&loaded) == 0 && loaded.balance == 500,
          "new state replaces the baseline after interrupted-write recovery");

    write_text("test-runtime/state-temp-target", "KEEP\n");
    CHECK(symlink("state-temp-target", temp) == 0,
          "prepare symlink as an unexpected interrupted temp object");
    write_text(STATE_GUARD_FILE, "BLOCKED_");
    CHECK(state_guard_reconcile() < 0 && !state_guard_is_open(),
          "recovery refuses a symlink at the state temp path and stays blocked");
    CHECK(exists(temp),
          "unexpected state temp symlink is preserved for manual inspection");
    remove_if_present(temp);
}

static void test_recovery_respects_uncertain_guard(void)
{
    PaymentState state = active_fixture();
    CHECK(save_state(&state) == 0,
          "prepare active state before startup guard recovery test");
    write_text(STATE_GUARD_FILE, "BLOCKED_");
    test_worker_ready = 1;
    test_fail_directory_fsync = 1;

    CHECK(recover_tx_low() < 0 && !test_worker_ready,
          "startup recovery keeps TX_LOW stopped while guard reconciliation fails");
    CHECK(!state_guard_is_open(),
          "failed startup reconciliation preserves the blocked guard");

    CHECK(recover_tx_low() == 0 && test_worker_ready,
          "startup recovery resumes only after state directory sync succeeds");
}

static void test_health_check_respects_uncertain_guard(void)
{
    PaymentState state = active_fixture();
    CHECK(save_state(&state) == 0,
          "prepare active state before periodic guard test");
    write_text(STATE_GUARD_FILE, "BLOCKED_");
    test_worker_ready = 1;
    test_fail_directory_fsync = 1;

    CHECK(ensure_active_tx_low() < 0 && !test_worker_ready,
          "periodic health check stops worker when guard cannot reconcile");
    CHECK(!state_guard_is_open(),
          "periodic health check leaves uncertain guard closed");

    CHECK(ensure_active_tx_low() == 0 && test_worker_ready,
          "periodic health check resumes only after successful reconciliation");
}

static void test_shutdown_signal_interrupts_accept(void)
{
    struct sigaction current;
    running = 1;

    CHECK(install_signal_handlers() == 0,
          "paymentd installs explicit shutdown signal handlers");
    CHECK(sigaction(SIGTERM, NULL, &current) == 0 &&
          current.sa_handler == handle_signal &&
          (current.sa_flags & SA_RESTART) == 0,
          "SIGTERM handler does not restart blocking accept");

    CHECK(raise(SIGTERM) == 0 && running == 0,
          "SIGTERM sets the main loop shutdown flag");

    running = 1;
}

static void test_missing_state_fails_closed(void)
{
    PaymentState state;
    remove_if_present(STATE_FILE);
    errno = 0;

    CHECK(load_state(&state) < 0,
          "missing payment state fails closed instead of creating a blank session");
    CHECK(!exists(STATE_FILE),
          "missing payment state is not silently recreated");
}

static void test_state_file_symlink_is_not_followed(void)
{
    PaymentState loaded;
    const char *target = "test-runtime/state-file-target";

    remove_if_present(STATE_FILE);
    remove_if_present(target);
    write_text(target, "KEEP\n");
    CHECK(symlink("state-file-target", STATE_FILE) == 0,
          "prepare symlink at the payment state path");
    CHECK(load_state(&loaded) < 0,
          "payment state reader rejects a symlink without following it");
    CHECK(exists(target),
          "payment state symlink target remains untouched after rejection");
}

static void test_balance_invariant(void)
{
    PaymentState state = active_fixture();
    state.balance = 750;
    CHECK(save_state(&state) < 0,
          "state writer rejects balances outside Rp500 multiples");
    state.balance = 500;
    CHECK(save_state(&state) == 0,
          "state writer accepts a valid Rp500 balance");
    PaymentState loaded;
    CHECK(load_state(&loaded) == 0 && loaded.balance == 500,
          "valid payment state survives save/load");

    long long now = (long long)time(NULL);
    char invalid_state[512];
    snprintf(invalid_state, sizeof(invalid_state),
             "{\"active\":1,\"balance\":750,\"last_event_id\":0,"
             "\"started_at\":%lld,\"expires_at\":0,"
             "\"coin_deadline\":%lld,\"owner_ip\":\"192.0.2.10\","
             "\"owner_mac\":\"02:00:00:00:00:10\","
             "\"committed\":0,\"paid_amount\":0,\"committed_at\":0}\n",
             now - 10, now + 50);
    write_text(STATE_FILE, invalid_state);
    CHECK(load_state(&loaded) < 0,
          "state reader rejects persisted balances outside Rp500 multiples");
}

static void test_queue_rotation_recovery_after_rename(void)
{
    PaymentState state = active_fixture();
    long long now = (long long)time(NULL);
    char event[160];

    CHECK(save_state(&state) == 0,
          "prepare active session for queue rotation recovery");

    snprintf(event, sizeof(event),
             "{\"id\":1,\"time\":%lld,\"nominal\":500,\"pulsa\":1}\n",
             now);
    write_text(EVENT_FILE, event);
    write_text(SEQ_FILE, "1\n");

    /* Simulate a crash after EVENT_FILE was renamed to PENDING_FILE. */
    CHECK(rename(EVENT_FILE, PENDING_FILE) == 0,
          "simulate interruption immediately after queue rename");
    CHECK(access(EVENT_FILE, F_OK) < 0,
          "event file may be absent after interrupted rotation");

    CHECK(flush_event_queue() == 0,
          "queue flush recovers and processes renamed pending events");

    PaymentState loaded;
    CHECK(load_state(&loaded) == 0 &&
          loaded.balance == 500 && loaded.last_event_id == 1,
          "recovered queue credits the event exactly once");
    CHECK(!exists(PENDING_FILE),
          "recovered pending queue is removed after durable processing");
    CHECK(exists(EVENT_FILE),
          "empty event queue is recreated after interrupted rotation");
}

static void test_pending_replay_after_unlink_failure(void)
{
    PaymentState state = active_fixture();
    long long now = (long long)time(NULL);
    CHECK(save_state(&state) == 0, "prepare active session for event replay");
    write_event(1, now, 500);

    test_fail_pending_unlink = 1;
    CHECK(process_pending() < 0,
          "pending unlink failure is reported after state is saved");
    CHECK(exists(PENDING_FILE),
          "pending file remains available after unlink failure");

    PaymentState loaded;
    CHECK(load_state(&loaded) == 0 &&
          loaded.balance == 500 && loaded.last_event_id == 1,
          "event credit is durably recorded before pending removal");

    CHECK(process_pending() == 0,
          "replayed pending event is safely consumed on retry");
    CHECK(load_state(&loaded) == 0 &&
          loaded.balance == 500 && loaded.last_event_id == 1,
          "replay does not credit the same event twice");
    CHECK(!exists(PENDING_FILE),
          "pending file is removed after successful replay");
}

static void test_pending_unlink_directory_fsync_failure_replay(void)
{
    PaymentState state = active_fixture();
    long long now = (long long)time(NULL);
    CHECK(save_state(&state) == 0,
          "prepare active session for pending unlink directory-sync test");
    write_event(1, now, 500);

    /*
     * The state-file rename sync is the first directory sync; pending unlink
     * is the second. Fail the second sync, after unlink(PENDING_FILE).
     */
    test_fail_directory_fsync_after = 2;
    CHECK(process_pending() < 0,
          "pending removal reports a parent-directory fsync failure");
    CHECK(!exists(PENDING_FILE),
          "pending name may already be absent when directory fsync fails");

    PaymentState loaded;
    CHECK(load_state(&loaded) == 0 &&
          loaded.balance == 500 && loaded.last_event_id == 1,
          "durable payment state records the credited event before pending unlink");

    /* Model a power-loss rollback where the un-synced pending name reappears. */
    write_event(1, now, 500);
    CHECK(process_pending() == 0,
          "replayed pending after uncertain unlink is consumed safely");
    CHECK(load_state(&loaded) == 0 &&
          loaded.balance == 500 && loaded.last_event_id == 1,
          "resurrected pending event cannot credit the balance twice");
    CHECK(!exists(PENDING_FILE),
          "resurrected pending is removed after successful directory sync");
}

static void test_directory_fsync_failure_replay(void)
{
    PaymentState state = active_fixture();
    long long now = (long long)time(NULL);
    CHECK(save_state(&state) == 0,
          "prepare active session for directory fsync failure test");
    write_event(1, now, 500);

    test_fail_directory_fsync = 1;
    CHECK(process_pending() < 0,
          "directory fsync failure is reported during state persistence");
    CHECK(exists(PENDING_FILE),
          "pending event is retained when state directory sync fails");

    PaymentState loaded;
    CHECK(load_state(&loaded) == 0 &&
          loaded.balance == 500 && loaded.last_event_id == 1,
          "renamed state remains readable after reported directory sync failure");

    CHECK(process_pending() == 0,
          "pending replay succeeds after transient directory sync failure");
    CHECK(load_state(&loaded) == 0 &&
          loaded.balance == 500 && loaded.last_event_id == 1,
          "directory sync retry never credits the same event twice");
    CHECK(!exists(PENDING_FILE),
          "pending is removed only after replay and directory sync succeed");
}

static void test_file_fsync_failure(void)
{
    PaymentState state = active_fixture();
    CHECK(save_state(&state) == 0,
          "prepare baseline state for file fsync failure test");

    state.balance = 500;
    test_fail_file_fsync = 1;
    CHECK(save_state(&state) < 0,
          "file fsync failure prevents state replacement");

    PaymentState loaded;
    CHECK(load_state(&loaded) == 0 && loaded.balance == 0,
          "old state remains intact when temporary state file fsync fails");
}

static void test_state_temp_symlink_is_not_followed(void)
{
    PaymentState state = active_fixture();
    write_text("test-runtime/state-temp-target", "KEEP\n");
    CHECK(symlink("state-temp-target",
                  "test-runtime/payment-session.json.tmp") == 0,
          "prepare symlink at the predictable state temporary path");

    CHECK(save_state(&state) < 0,
          "state writer refuses a pre-existing temporary symlink");
    CHECK(!state_guard_is_open() && !test_worker_ready,
          "unsafe state temp closes the persistent guard and stops TX_LOW");

    FILE *fp = fopen("test-runtime/state-temp-target", "r");
    char value[32] = {0};
    int read_ok = fp && fgets(value, sizeof(value), fp) != NULL;
    if (fp) fclose(fp);
    CHECK(read_ok && strcmp(value, "KEEP\n") == 0,
          "state writer does not truncate the symlink target");
    CHECK(exists("test-runtime/payment-session.json.tmp"),
          "unexpected temporary path is preserved for manual inspection");
}

static void test_state_save_failure(void)
{
    PaymentState baseline = active_fixture();
    baseline.balance = 500;
    baseline.last_event_id = 1;
    CHECK(save_state(&baseline) == 0,
          "prepare previously committed event state for rename failure test");

    long long now = (long long)time(NULL);
    write_event(2, now, 500);
    test_fail_rename = 1;

    CHECK(process_pending() < 0,
          "state rename failure stops pending processing");
    CHECK(exists(PENDING_FILE),
          "pending remains when state persistence fails");

    PaymentState loaded;
    CHECK(load_state(&loaded) == 0 &&
          loaded.balance == 500 && loaded.last_event_id == 1,
          "failed state save leaves previous durable state intact");

    CHECK(process_pending() == 0,
          "pending event succeeds after transient persistence failure");
    CHECK(load_state(&loaded) == 0 &&
          loaded.balance == 1000 && loaded.last_event_id == 2,
          "retry credits the event exactly once");
}

static void test_out_of_order_events_are_held(void)
{
    PaymentState state = active_fixture();
    long long now = (long long)time(NULL);
    CHECK(save_state(&state) == 0,
          "prepare active session for event ordering test");

    char events[320];
    snprintf(events, sizeof(events),
             "{\"id\":2,\"time\":%lld,\"nominal\":500,\"pulsa\":1}\n"
             "{\"id\":1,\"time\":%lld,\"nominal\":500,\"pulsa\":1}\n",
             now, now);
    write_text(PENDING_FILE, events);
    write_text(SEQ_FILE, "2\n");

    CHECK(process_pending() < 0,
          "out-of-order event IDs are rejected before queue processing");

    PaymentState loaded;
    CHECK(load_state(&loaded) == 0 &&
          loaded.balance == 0 && loaded.last_event_id == 0,
          "out-of-order queue cannot partially credit a higher ID");
    CHECK(exists(PENDING_FILE),
          "out-of-order pending queue is retained for inspection");
}

static void test_ordered_replay_with_old_events(void)
{
    PaymentState state = active_fixture();
    long long now = (long long)time(NULL);
    state.last_event_id = 2;
    CHECK(save_state(&state) == 0,
          "prepare state with already processed event IDs");

    char events[480];
    snprintf(events, sizeof(events),
             "{\"id\":1,\"time\":%lld,\"nominal\":500,\"pulsa\":1}\n"
             "{\"id\":2,\"time\":%lld,\"nominal\":500,\"pulsa\":1}\n"
             "{\"id\":3,\"time\":%lld,\"nominal\":500,\"pulsa\":1}\n",
             now, now, now);
    write_text(PENDING_FILE, events);
    write_text(SEQ_FILE, "3\n");

    CHECK(process_pending() == 0,
          "ordered pending queue accepts already processed replay prefix");
    PaymentState loaded;
    CHECK(load_state(&loaded) == 0 &&
          loaded.balance == 500 && loaded.last_event_id == 3,
          "ordered replay skips old IDs and credits only the new event");
}

static void test_sequence_cannot_trail_state(void)
{
    PaymentState state = active_fixture();
    long long now = (long long)time(NULL);
    state.last_event_id = 5;
    CHECK(save_state(&state) == 0,
          "prepare state with a previously processed event ID");
    write_event(6, now, 500);
    write_text(SEQ_FILE, "4\n");

    CHECK(process_pending() < 0,
          "sequence lower than last_event_id blocks pending processing");
    PaymentState loaded;
    CHECK(load_state(&loaded) == 0 &&
          loaded.balance == 0 && loaded.last_event_id == 5,
          "stale sequence cannot alter credited balance or state");
    CHECK(exists(PENDING_FILE),
          "pending queue remains intact for manual recovery");
}

static void test_sequence_file_is_canonical(void)
{
    write_text(SEQ_FILE, "0\n");
    CHECK(validate_sequence_floor(0, NULL) == 0,
          "canonical one-line sequence is accepted");

    const char *invalid[] = {
        "+1\n",
        " 1\n",
        "1 \n",
        "1\n\n",
        "1",
        "18446744073709551616\n",
        "1x\n"
    };
    const char *labels[] = {
        "leading plus sign is rejected",
        "leading whitespace is rejected",
        "trailing whitespace is rejected",
        "extra blank record is rejected",
        "missing final newline is rejected",
        "unsigned integer overflow is rejected",
        "trailing junk is rejected"
    };

    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        write_text(SEQ_FILE, invalid[i]);
        CHECK(validate_sequence_floor(0, NULL) < 0, labels[i]);
    }
}

static void test_pending_id_cannot_exceed_sequence(void)
{
    PaymentState state = active_fixture();
    long long now = (long long)time(NULL);
    state.last_event_id = 4;
    CHECK(save_state(&state) == 0,
          "prepare state before a potentially reused pending event ID");
    write_event(6, now, 500);
    write_text(SEQ_FILE, "5\n");

    CHECK(process_pending() < 0,
          "pending event ID above stored sequence is rejected");
    PaymentState loaded;
    CHECK(load_state(&loaded) == 0 &&
          loaded.balance == 0 && loaded.last_event_id == 4,
          "event beyond sequence cannot change balance or last_event_id");
    CHECK(exists(PENDING_FILE),
          "pending event beyond sequence remains available for audit");
}

static void test_missing_sequence_fails_closed(void)
{
    PaymentState state = active_fixture();
    long long now = (long long)time(NULL);
    CHECK(save_state(&state) == 0,
          "prepare active session for missing sequence test");
    write_event(1, now, 500);
    remove_if_present(SEQ_FILE);

    CHECK(process_pending() < 0,
          "missing sequence blocks pending processing");
    PaymentState loaded;
    CHECK(load_state(&loaded) == 0 && loaded.balance == 0 &&
          loaded.last_event_id == 0,
          "missing sequence cannot credit or advance payment state");
    CHECK(exists(PENDING_FILE),
          "pending queue is retained when sequence is missing");
}

static void test_sequence_symlink_is_rejected(void)
{
    const char *target = "test-runtime/sequence-target";
    remove_if_present(SEQ_FILE);
    remove_if_present(target);
    write_text(target, "0\n");
    CHECK(symlink("sequence-target", SEQ_FILE) == 0,
          "prepare sequence symlink fixture");
    CHECK(validate_sequence_floor(0, NULL) < 0,
          "sequence reader rejects symlink without following it");
    CHECK(exists(target),
          "sequence symlink target remains untouched");
}

static void test_quarantine_symlink_is_rejected(void)
{
    const char *target = "test-runtime/bad-target";
    long long now = (long long)time(NULL);
    char tail[160];
    remove_if_present(BAD_FILE);
    remove_if_present(target);
    write_text(target, "KEEP\\n");
    CHECK(symlink("bad-target", BAD_FILE) == 0,
          "prepare quarantine symlink fixture");
    snprintf(tail, sizeof(tail),
             "{\"id\":4,\"time\":%lld,\"nominal\":500",
             now);
    write_text(PENDING_FILE, tail);
    CHECK(process_pending() < 0,
          "quarantine writer rejects symlink without following it");
    CHECK(exists(PENDING_FILE) && exists(target),
          "pending tail and quarantine symlink target remain intact");
}

static void test_invalid_denomination(void)
{
    long long now = (long long)time(NULL);
    write_event(3, now, 750);
    CHECK(process_pending() == 0,
          "malformed denomination event is consumed without crashing");

    PaymentState loaded;
    CHECK(load_state(&loaded) == 0 &&
          loaded.balance == 0 && loaded.last_event_id == 3,
          "non-Rp500 event is ignored without changing balance");
}

static void test_malformed_complete_event_is_held(void)
{
    write_text(PENDING_FILE, "{not-valid-json}\n");
    CHECK(process_pending() < 0,
          "malformed complete event causes a safe processing failure");
    CHECK(exists(PENDING_FILE),
          "malformed complete event is retained for inspection");
    CHECK(!exists(BAD_FILE),
          "complete malformed event is not silently quarantined");
}

static void test_incomplete_tail_quarantine(void)
{
    long long now = (long long)time(NULL);
    char tail[160];
    snprintf(tail, sizeof(tail),
             "{\"id\":4,\"time\":%lld,\"nominal\":500",
             now);
    write_text(PENDING_FILE, tail);

    CHECK(process_pending() == 0,
          "incomplete final event tail is isolated without blocking queue");
    CHECK(exists(BAD_FILE),
          "incomplete final event tail is copied to quarantine");
    CHECK(!exists(PENDING_FILE),
          "pending queue is cleared after incomplete tail quarantine");

    FILE *fp = fopen(BAD_FILE, "r");
    char line[200] = {0};
    int read_ok = fp && fgets(line, sizeof(line), fp) != NULL;
    if (fp) fclose(fp);
    CHECK(read_ok && strstr(line, "\"id\":4") != NULL,
          "quarantine retains the original incomplete event data");
}

static void test_cancel_does_not_restart_after_uncertain_state_sync(void)
{
    PaymentState state = active_fixture();
    char response[512];

    state.balance = 500;
    CHECK(save_state(&state) == 0,
          "prepare active balance before ambiguous CANCEL persistence");

    test_worker_ready = 1;
    test_start_for_calls = 0;
    test_fail_directory_fsync = 1;

    handle_cancel("192.0.2.10", "02:00:00:00:00:10",
                  response, sizeof(response));

    CHECK(strstr(response, "state_sync_uncertain") != NULL,
          "CANCEL reports uncertain directory sync after state rename");
    CHECK(!test_worker_ready && test_start_for_calls == 0,
          "CANCEL does not restart TX_LOW after cleared state was published");

    PaymentState loaded;
    CHECK(load_state(&loaded) == 0 &&
          loaded.active == 0 && loaded.balance == 0,
          "published CANCEL state remains cleared after directory sync error");
}

static void test_commit_stops_worker_after_uncertain_state_sync(void)
{
    PaymentState state = active_fixture();
    char response[512];

    state.balance = 500;
    CHECK(save_state(&state) == 0,
          "prepare active balance before ambiguous COMMIT persistence");

    test_worker_ready = 1;
    test_fail_directory_fsync = 1;

    handle_commit("192.0.2.10", "02:00:00:00:00:10",
                  response, sizeof(response));

    CHECK(strstr(response, "state_sync_uncertain") != NULL,
          "COMMIT reports uncertain directory sync after state rename");
    CHECK(!test_worker_ready,
          "COMMIT stops TX_LOW after committed state was published");

    PaymentState loaded;
    CHECK(load_state(&loaded) == 0 &&
          loaded.committed == 1 && loaded.paid_amount == 500 &&
          loaded.balance == 0,
          "published committed payment remains available for retry");
}

static void test_commit_ack_idempotency(void)
{
    PaymentState state = active_fixture();
    char response[512];

    state.balance = 500;
    CHECK(save_state(&state) == 0,
          "prepare paid session for COMMIT/ACK tests");

    handle_commit("192.0.2.10", "02:00:00:00:00:10",
                  response, sizeof(response));
    CHECK(strstr(response, "committed") != NULL,
          "COMMIT persists payment before stopping the coin worker");

    PaymentState loaded;
    CHECK(load_state(&loaded) == 0 &&
          loaded.committed == 1 && loaded.paid_amount == 500 &&
          loaded.balance == 0,
          "committed payment state passes persistence validation");

    /* Simulate a lost COMMIT response: retry must reuse the same payment. */
    long long original_committed_at = loaded.committed_at;
    long long original_expires_at = loaded.expires_at;
    handle_commit("192.0.2.10", "02:00:00:00:00:10",
                  response, sizeof(response));
    CHECK(strstr(response, "already_committed") != NULL &&
          strstr(response, "\"committed\":1") != NULL,
          "COMMIT retry while ACK is pending returns the existing payment");
    CHECK(load_state(&loaded) == 0 &&
          loaded.committed == 1 && loaded.paid_amount == 500 &&
          loaded.balance == 0 &&
          loaded.committed_at == original_committed_at &&
          loaded.expires_at == original_expires_at,
          "COMMIT retry does not debit again or extend the paid session");

    handle_ack("192.0.2.10", "02:00:00:00:00:10",
               response, sizeof(response));
    CHECK(strstr(response, "acknowledged") != NULL,
          "ACK advances committed state from 1 to 2");

    CHECK(load_state(&loaded) == 0 && loaded.committed == 2,
          "acknowledged state survives save/load");

    handle_ack("192.0.2.10", "02:00:00:00:00:10",
               response, sizeof(response));
    CHECK(strstr(response, "already_acknowledged") != NULL,
          "repeated ACK is idempotent");

    handle_cancel("192.0.2.10", "02:00:00:00:00:10",
                  response, sizeof(response));
    CHECK(strstr(response, "committed_session_protected") != NULL,
          "CANCEL cannot erase a committed payment");

    handle_commit("192.0.2.10", "02:00:00:00:00:10",
                  response, sizeof(response));
    CHECK(strstr(response, "already_committed") != NULL,
          "repeated COMMIT returns the existing committed payment");
}

static void test_commit_stop_failure_can_retry_without_duplicate_charge(void)
{
    PaymentState state = active_fixture();
    char response[512];

    state.balance = 500;
    CHECK(save_state(&state) == 0,
          "prepare paid session before TX_LOW STOP failure retry test");

    test_fail_tx_low_stop = 1;
    handle_commit("192.0.2.10", "02:00:00:00:00:10",
                  response, sizeof(response));
    CHECK(strstr(response, "tx_low_stop_failed") != NULL &&
          strstr(response, "\"committed\":1") != NULL,
          "COMMIT reports STOP failure while preserving committed payment");

    PaymentState loaded;
    CHECK(load_state(&loaded) == 0 &&
          loaded.committed == 1 && loaded.paid_amount == 500 &&
          loaded.balance == 0,
          "STOP failure does not roll back or duplicate the committed balance");

    long long original_committed_at = loaded.committed_at;
    long long original_expires_at = loaded.expires_at;
    handle_commit("192.0.2.10", "02:00:00:00:00:10",
                  response, sizeof(response));
    CHECK(strstr(response, "already_committed") != NULL &&
          strstr(response, "\"committed\":1") != NULL,
          "COMMIT retry rechecks STOP and reuses the pending payment");

    CHECK(load_state(&loaded) == 0 &&
          loaded.committed == 1 && loaded.paid_amount == 500 &&
          loaded.balance == 0 &&
          loaded.committed_at == original_committed_at &&
          loaded.expires_at == original_expires_at &&
          test_worker_ready == 0,
          "successful STOP retry preserves amount and expiry without recharging");
}

static void test_ack_reports_uncertain_state_sync(void)
{
    PaymentState state = active_fixture();
    char response[512];

    state.balance = 500;
    CHECK(save_state(&state) == 0,
          "prepare active session before uncertain ACK test");

    handle_commit("192.0.2.10", "02:00:00:00:00:10",
                  response, sizeof(response));
    CHECK(strstr(response, "committed") != NULL,
          "COMMIT establishes committed state before ACK durability test");

    test_fail_directory_fsync = 1;
    handle_ack("192.0.2.10", "02:00:00:00:00:10",
               response, sizeof(response));
    CHECK(strstr(response, "state_sync_uncertain") != NULL,
          "ACK distinguishes published state with uncertain directory sync");

    PaymentState loaded;
    CHECK(load_state(&loaded) == 0 &&
          loaded.committed == 2 && loaded.paid_amount == 500 &&
          loaded.expires_at > loaded.committed_at,
          "ACK transition remains published without changing payment details");

    handle_ack("192.0.2.10", "02:00:00:00:00:10",
               response, sizeof(response));
    CHECK(strstr(response, "already_acknowledged") != NULL,
          "retry after uncertain ACK safely observes acknowledged state");
}

static void test_commit_flushes_queued_coin_before_locking_payment(void)
{
    PaymentState state = active_fixture();
    long long now = (long long)time(NULL);
    char response[512];
    state.balance = 500;
    CHECK(save_state(&state) == 0,
          "prepare active session before COMMIT queued-event test");
    write_event(1, now, 500);

    handle_commit("192.0.2.10", "02:00:00:00:00:10",
                  response, sizeof(response));

    PaymentState loaded;
    CHECK(strstr(response, "committed") != NULL,
          "COMMIT succeeds after flushing a valid queued coin");
    CHECK(load_state(&loaded) == 0 &&
          loaded.committed == 1 && loaded.paid_amount == 1000 &&
          loaded.balance == 0 && loaded.last_event_id == 1,
          "COMMIT includes the queued coin exactly once in paid amount");
    CHECK(!exists(PENDING_FILE),
          "COMMIT does not leave the credited event pending");
}

static void test_cancel_flushes_queued_coin_before_forfeiting_balance(void)
{
    PaymentState state = active_fixture();
    long long now = (long long)time(NULL);
    char response[512];
    state.balance = 500;
    CHECK(save_state(&state) == 0,
          "prepare active session before CANCEL queued-event test");
    write_event(1, now, 500);

    handle_cancel("192.0.2.10", "02:00:00:00:00:10",
                  response, sizeof(response));

    PaymentState loaded;
    CHECK(strstr(response, "cancelled") != NULL,
          "CANCEL succeeds after flushing a valid queued coin");
    CHECK(load_state(&loaded) == 0 &&
          loaded.active == 0 && loaded.balance == 0 &&
          loaded.last_event_id == 1,
          "CANCEL forfeits the fully reconciled balance and preserves event ID");
    CHECK(!exists(PENDING_FILE),
          "CANCEL does not leave the credited event pending for a later session");
}

static void test_expiry_flushes_pre_deadline_coin_before_expiring(void)
{
    PaymentState state = active_fixture();
    long long now = (long long)time(NULL);
    state.coin_deadline = now - 1;
    CHECK(save_state(&state) == 0,
          "prepare expired session before queued-event expiry test");
    write_event(1, state.coin_deadline - 1, 500);

    CHECK(expire_payment_session() == 0,
          "expiry reconciles queued events before deciding session expiry");

    PaymentState loaded;
    CHECK(load_state(&loaded) == 0 &&
          loaded.active == 1 && loaded.balance == 500 &&
          loaded.last_event_id == 1 && loaded.coin_deadline > now,
          "coin timestamped before deadline extends session instead of being discarded");
    CHECK(!exists(PENDING_FILE),
          "expiry consumes the reconciled pending event");
}

static void test_expiry_preserves_event_sequence(void)
{
    PaymentState state = active_fixture();
    char response[512];
    (void)response;

    state.balance = 500;
    state.last_event_id = 77;
    state.coin_deadline = (long long)time(NULL) - 1;
    CHECK(save_state(&state) == 0,
          "prepare expired session with a nonzero event sequence");

    CHECK(expire_payment_session() == 0,
          "expired uncommitted session is safely cleared");

    PaymentState loaded;
    CHECK(load_state(&loaded) == 0 &&
          loaded.active == 0 && loaded.balance == 0 &&
          loaded.last_event_id == 77,
          "expiry clears session balance but preserves last_event_id");
}

static void test_repeated_start_does_not_extend_coin_window(void)
{
    PaymentState state = active_fixture();
    long long now = (long long)time(NULL);
    state.balance = 500;
    state.coin_deadline = now + 40;
    long long original_deadline = state.coin_deadline;
    CHECK(save_state(&state) == 0,
          "prepare active session with an existing coin deadline");

    char response[512];
    handle_start("192.0.2.10", "02:00:00:00:00:10",
                 response, sizeof(response));

    CHECK(strstr(response, "resumed") != NULL,
          "same owner can resume an active session");
    PaymentState loaded;
    CHECK(load_state(&loaded) == 0 &&
          loaded.coin_deadline == original_deadline,
          "repeated START preserves the original coin deadline");
    CHECK(test_start_for_calls == 1 &&
          test_last_start_for_seconds >= 35 &&
          test_last_start_for_seconds <= 40,
          "resumed TX_LOW uses only the remaining deadline, not a fresh window");
}

static void test_health_check_fails_closed_on_state_errors(void)
{
    PaymentState state = active_fixture();
    const char *lock_target = "test-runtime/state-lock-target";
    const char *state_target = "test-runtime/state-file-target";

    CHECK(save_state(&state) == 0,
          "prepare active state for fail-closed health-check tests");

    write_text(lock_target, "LOCK TARGET\\n");
    remove_if_present(STATE_LOCK_FILE);
    CHECK(symlink(lock_target, STATE_LOCK_FILE) == 0,
          "prepare state-lock symlink to force lock acquisition failure");
    test_worker_ready = 1;
    CHECK(ensure_active_tx_low() < 0,
          "health check rejects an unsafe state-lock path");
    CHECK(!test_worker_ready,
          "health check stops TX_LOW when state lock cannot be acquired");
    CHECK(!tx_low_reconciled_valid,
          "failed state-lock validation invalidates the reconciliation marker");
    remove_if_present(STATE_LOCK_FILE);
    remove_if_present(lock_target);

    write_text(state_target, "not a payment state\\n");
    remove_if_present(STATE_FILE);
    CHECK(symlink(state_target, STATE_FILE) == 0,
          "prepare state-file symlink to force state loading failure");
    test_worker_ready = 1;
    CHECK(ensure_active_tx_low() < 0,
          "health check rejects an unsafe payment-state file");
    CHECK(!test_worker_ready,
          "health check stops TX_LOW when payment state cannot be loaded");
    CHECK(!tx_low_reconciled_valid,
          "state-load failure invalidates the reconciliation marker");
    remove_if_present(STATE_FILE);
    remove_if_present(state_target);
}

static void test_periodic_worker_health_recovery(void)
{
    PaymentState state = active_fixture();
    CHECK(save_state(&state) == 0,
          "prepare active session for periodic TX_LOW health check");

    test_worker_ready = 0;
    tx_low_reconciled_event_id = state.last_event_id;
    tx_low_reconciled_valid = 1;

    CHECK(ensure_active_tx_low() == 0,
          "health check restores a missing worker during active coin window");
    CHECK(test_worker_ready,
          "periodic health recovery reaches simulated READY");
    CHECK(tx_low_reconciled_valid &&
          tx_low_reconciled_event_id == state.last_event_id,
          "health recovery preserves the matching event reconciliation marker");
}

static void test_startup_recovery(void)
{
    PaymentState state = active_fixture();
    CHECK(save_state(&state) == 0,
          "prepare persisted active session for daemon recovery");
    test_worker_ready = 0;

    CHECK(recover_tx_low() == 0,
          "startup recovery reconstructs TX_LOW from persisted deadline");
    CHECK(test_worker_ready,
          "recovered TX_LOW worker reaches simulated READY");
    CHECK(tx_low_reconciled_valid &&
          tx_low_reconciled_event_id == state.last_event_id,
          "recovery initializes the reconciliation marker");
}

static void test_startup_recovery_flushes_coin_event_before_deadline(void)
{
    PaymentState state = active_fixture();
    long long now = (long long)time(NULL);
    long long original_deadline = state.coin_deadline;
    char event[160];
    PaymentState loaded;

    CHECK(save_state(&state) == 0,
          "prepare active session before startup event recovery");

    snprintf(event, sizeof(event),
             "{\"id\":1,\"time\":%lld,\"nominal\":500,\"pulsa\":1}\n",
             now);
    write_text(EVENT_FILE, event);
    write_text(SEQ_FILE, "1\n");
    test_worker_ready = 0;

    CHECK(recover_tx_low() == 0,
          "startup recovery flushes queued coin event before restoring TX_LOW");
    CHECK(load_state(&loaded) == 0 &&
          loaded.balance == 500 && loaded.last_event_id == 1,
          "startup recovery credits the queued coin exactly once");
    CHECK(loaded.coin_deadline > original_deadline &&
          loaded.coin_deadline >= now + coin_window_duration - 1,
          "startup recovery uses the deadline extended by the queued coin");
    CHECK(test_worker_ready,
          "startup recovery leaves TX_LOW READY after event reconciliation");
    CHECK(test_start_for_calls >= 2 &&
          test_last_start_for_seconds > 0 &&
          test_last_start_for_seconds <= coin_window_duration &&
          test_last_start_for_seconds >= coin_window_duration - 2,
          "final TX_LOW start uses the remaining extended deadline, not a fresh unrelated window");
    CHECK(tx_low_reconciled_valid && tx_low_reconciled_event_id == 1,
          "startup recovery reconciliation marker includes the recovered event");
    CHECK(!exists(PENDING_FILE) && exists(EVENT_FILE),
          "startup recovery consumes pending event and recreates the live queue");
}


static void test_paymentd_readiness_lock_lifecycle(void)
{
    int first = acquire_ready_lock();
    CHECK(first >= 0,
          "paymentd acquires readiness lock after startup recovery and socket setup");
    int second = acquire_ready_lock();
    CHECK(second < 0,
          "a second readiness owner cannot claim an already-held readiness lock");
    if (first >= 0)
        close(first);
    int third = acquire_ready_lock();
    CHECK(third >= 0,
          "readiness lock becomes available after paymentd releases it");
    if (third >= 0)
        close(third);
}

static void test_daemon_single_instance_lock(void)
{
    int first = acquire_daemon_lock();
    CHECK(first >= 0,
          "first paymentd instance acquires the process-wide daemon lock");

    int second = acquire_daemon_lock();
    CHECK(second < 0,
          "second paymentd instance is rejected while the first holds the lock");

    if (first >= 0)
        close(first);

    int third = acquire_daemon_lock();
    CHECK(third >= 0,
          "daemon lock becomes available after the owning instance exits");
    if (third >= 0)
        close(third);
}


static void test_event_queue_rejects_symlinks(void)
{
    struct stat st;
    const char *pending_target = "test-runtime/pending-target";
    const char *event_target = "test-runtime/event-target";

    write_text(pending_target,
               "{\"id\":1,\"time\":1700000000,\"nominal\":500,\"pulsa\":1}\n");
    CHECK(symlink(pending_target, PENDING_FILE) == 0,
          "create pending-queue symlink fixture");
    CHECK(flush_event_queue() < 0,
          "pending queue symlink is rejected without following its target");
    CHECK(lstat(PENDING_FILE, &st) == 0 && S_ISLNK(st.st_mode) &&
          exists(pending_target),
          "pending symlink and its target remain untouched after rejection");

    remove_if_present(PENDING_FILE);
    remove_if_present(pending_target);

    write_text(event_target,
               "{\"id\":1,\"time\":1700000000,\"nominal\":500,\"pulsa\":1}\n");
    CHECK(symlink(event_target, EVENT_FILE) == 0,
          "create active event-log symlink fixture");
    CHECK(flush_event_queue() < 0,
          "active event-log symlink is rejected during queue rotation");
    CHECK(lstat(EVENT_FILE, &st) == 0 && S_ISLNK(st.st_mode) &&
          exists(event_target),
          "active event-log symlink and target remain untouched after rejection");
}

static void test_intent_blocks_payment_queue(void)
{
    PaymentState state = active_fixture();
    const char *event = "{\"id\":1,\"time\":1700000000,\"nominal\":500,\"pulsa\":1}\n";
    write_text(EVENT_FILE, event);
    write_text(SEQ_FILE, "1\n");
    write_text(INTENT_FILE, event);
    CHECK(flush_event_queue() < 0,
          "paymentd refuses to process queues while durable intent exists");
    CHECK(exists(EVENT_FILE) && !exists(PENDING_FILE),
          "intent gate prevents event rotation and preserves active log");
    remove_if_present(INTENT_FILE);
    write_text(INTENT_TEMP_FILE, "{\"id\":");
    CHECK(flush_event_queue() < 0,
          "paymentd also blocks on an incomplete intent temp");
    CHECK(exists(EVENT_FILE) && !exists(PENDING_FILE),
          "incomplete intent temp cannot trigger queue processing");
    (void)state;
}

int main(void)
{
    reset_runtime();
    test_event_queue_rejects_symlinks();
    test_socket_path_rejects_unsafe_objects();
    test_socket_cleanup_requires_owned_inode();

    reset_runtime();
    test_intent_blocks_payment_queue();
    reset_runtime();
    test_lock_file_rejects_unsafe_objects();
    test_guard_blocks_worker_activation();
    reset_runtime();
    test_uncertain_state_sync_keeps_worker_blocked();
    reset_runtime();
    test_interrupted_state_temp_recovery();
    reset_runtime();
    test_recovery_respects_uncertain_guard();
    reset_runtime();
    test_health_check_respects_uncertain_guard();
    reset_runtime();
    test_shutdown_signal_interrupts_accept();
    reset_runtime();
    test_paymentd_readiness_lock_lifecycle();
    reset_runtime();
    test_daemon_single_instance_lock();

    reset_runtime();
    test_missing_state_fails_closed();

    reset_runtime();
    test_state_file_symlink_is_not_followed();

    reset_runtime();
    test_balance_invariant();

    reset_runtime();
    PaymentState state = active_fixture();
    CHECK(save_state(&state) == 0, "create baseline state for event tests");
    test_queue_rotation_recovery_after_rename();
    test_pending_replay_after_unlink_failure();
    reset_runtime();
    test_pending_unlink_directory_fsync_failure_replay();

    reset_runtime();
    test_directory_fsync_failure_replay();
    reset_runtime();
    test_file_fsync_failure();
    reset_runtime();
    test_state_temp_symlink_is_not_followed();

    reset_runtime();
    test_state_save_failure();
    test_out_of_order_events_are_held();

    reset_runtime();
    test_ordered_replay_with_old_events();

    reset_runtime();
    test_sequence_cannot_trail_state();
    test_missing_sequence_fails_closed();
    test_sequence_file_is_canonical();
    test_pending_id_cannot_exceed_sequence();

    reset_runtime();
    test_sequence_symlink_is_rejected();

    reset_runtime();
    test_quarantine_symlink_is_rejected();

    reset_runtime();
    test_invalid_denomination();
    test_malformed_complete_event_is_held();
    test_incomplete_tail_quarantine();

    reset_runtime();
    test_cancel_does_not_restart_after_uncertain_state_sync();
    test_commit_stops_worker_after_uncertain_state_sync();
    test_commit_ack_idempotency();
    reset_runtime();
    test_commit_stop_failure_can_retry_without_duplicate_charge();
    reset_runtime();
    test_ack_reports_uncertain_state_sync();

    reset_runtime();
    test_commit_flushes_queued_coin_before_locking_payment();
    test_cancel_flushes_queued_coin_before_forfeiting_balance();
    test_expiry_flushes_pre_deadline_coin_before_expiring();
    test_expiry_preserves_event_sequence();

    reset_runtime();
    test_repeated_start_does_not_extend_coin_window();

    reset_runtime();
    test_health_check_fails_closed_on_state_errors();

    reset_runtime();
    test_periodic_worker_health_recovery();

    reset_runtime();
    test_startup_recovery();

    reset_runtime();
    test_startup_recovery_flushes_coin_event_before_deadline();

    if (failures) {
        fprintf(stderr, "\n%d test(s) failed.\n", failures);
        return 1;
    }

    printf("\nAll paymentd host-side tests passed.\n");
    return 0;
}
