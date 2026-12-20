/*
 * Isolated tests for strict CoinPulse event-sequence parsing.
 * No serial device or router paths are used.
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#define main koin_daemon_main
#include "../koin.c"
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

static void write_sequence(const char *path, const char *content)
{
    FILE *fp = fopen(path, "w");
    if (!fp) {
        perror(path);
        _exit(2);
    }
    if (fputs(content, fp) == EOF || fclose(fp) != 0) {
        perror("write_sequence");
        _exit(2);
    }
}

static void expect_sequence(Config *cfg, const char *content,
                            int expected_result, long long expected_id,
                            const char *message)
{
    long long id = -99;
    write_sequence(cfg->seq_file, content);
    int result = baca_sequence(cfg, &id);
    CHECK(result == expected_result &&
          (expected_result != 0 || id == expected_id), message);
}

static void test_serial_read_result(void)
{
    int pipefd[2] = {-1, -1};
    unsigned char data = 0xff;
    struct pollfd pfd;
    CHECK(pipe(pipefd) == 0, "create isolated serial-read pipe");
    if (pipefd[0] < 0 || pipefd[1] < 0) return;

    CHECK(write(pipefd[1], "\0\0", 2) == 2,
          "write two pulse bytes before simulated serial disconnect");
    close(pipefd[1]);

    pfd.fd = pipefd[0];
    pfd.events = POLLIN;
    pfd.revents = 0;
    CHECK(poll(&pfd, 1, 1000) > 0 &&
          (pfd.revents & (POLLIN | POLLHUP)) == (POLLIN | POLLHUP),
          "buffered pulse data remains readable with POLLIN and POLLHUP");

    CHECK(read_serial_byte(pipefd[0], &data) == 1 && data == 0x00,
          "serial reader drains first zero pulse byte before disconnect");
    pfd.revents = 0;
    CHECK(poll(&pfd, 1, 1000) > 0 &&
          (pfd.revents & (POLLIN | POLLHUP)) == (POLLIN | POLLHUP),
          "remaining buffered pulse keeps POLLIN asserted with POLLHUP");
    CHECK(read_serial_byte(pipefd[0], &data) == 1 && data == 0x00,
          "serial reader drains final buffered pulse byte after disconnect");

    pfd.revents = 0;
    CHECK(poll(&pfd, 1, 1000) > 0 && (pfd.revents & POLLHUP) &&
          !(pfd.revents & POLLIN),
          "POLLHUP remains after buffered pulse bytes are drained");
    CHECK(read_serial_byte(pipefd[0], &data) == 0,
          "serial reader reports EOF only after buffered bytes are drained");
    close(pipefd[0]);
    CHECK(read_serial_byte(-1, &data) == -1,
          "serial reader reports a fatal descriptor error");
}

static void test_pulse_denomination(void)
{
    Config cfg;
    config_default(&cfg);
    CHECK(nominal_for_pulses(&cfg, 1) == 500,
          "one pulse maps to the configured first denomination");
    CHECK(nominal_for_pulses(&cfg, 3) == 1000,
          "three pulses map to the configured third denomination");
    CHECK(nominal_for_pulses(&cfg, 0) == 0 &&
          nominal_for_pulses(&cfg, SLOT_KOIN + 1) == 0,
          "out-of-range pulse counts are not assigned a denomination");
    cfg.nominal[1] = 0;
    CHECK(nominal_for_pulses(&cfg, 2) == 0,
          "disabled denomination remains unknown instead of being guessed");
}

static void test_event_tail_recovery(void)
{
    const char *event_path = "test-runtime/events.log";
    const char *bad_path = "test-runtime/events.bad";
    const char *valid = "{\"id\":7,\"time\":1700000000,\"nominal\":500,\"pulsa\":1}";
    char buffer[512] = {0};
    int fd;

    unlink(event_path);
    unlink(bad_path);
    write_sequence(event_path, valid);
    fd = open(event_path, O_RDWR | O_APPEND);
    CHECK(fd >= 0, "open event log with a complete record missing its newline");
    if (fd >= 0) {
        CHECK(recover_event_tail(fd, bad_path) == 0,
              "complete final event without newline is completed, not discarded");
        close(fd);
    }
    FILE *fp = fopen(event_path, "r");
    int complete_ok = fp && fgets(buffer, sizeof(buffer), fp) &&
                      strcmp(buffer, "{\"id\":7,\"time\":1700000000,\"nominal\":500,\"pulsa\":1}\n") == 0;
    if (fp) fclose(fp);
    CHECK(complete_ok, "recovered complete event remains a valid newline-terminated record");
    CHECK(access(bad_path, F_OK) < 0,
          "complete event recovery does not quarantine valid credit data");

    /*
     * paymentd accepts any positive nominal as a syntactically valid event;
     * its business rules decide later whether the amount is creditable.
     */
    unlink(event_path);
    write_sequence(event_path,
                   "{\"id\":8,\"time\":1700000000,\"nominal\":250,\"pulsa\":1}");
    fd = open(event_path, O_RDWR | O_APPEND);
    CHECK(fd >= 0, "open complete event with a non-creditable nominal");
    if (fd >= 0) {
        CHECK(recover_event_tail(fd, bad_path) == 0,
              "syntactically valid event is not rejected by recovery business rules");
        close(fd);
    }
    memset(buffer, 0, sizeof(buffer));
    fp = fopen(event_path, "r");
    int noncreditable_ok = fp && fgets(buffer, sizeof(buffer), fp) &&
        strcmp(buffer, "{\"id\":8,\"time\":1700000000,\"nominal\":250,\"pulsa\":1}\n") == 0;
    if (fp) fclose(fp);
    CHECK(noncreditable_ok,
          "non-creditable but valid event remains in the active queue");

    memset(buffer, 0, sizeof(buffer));
    unlink(event_path);
    unlink(bad_path);
    write_sequence(event_path,
                   "{\"id\":7,\"time\":1700000000,\"nominal\":500,\"pulsa\":1}\n"
                   "{\"id\":8,\"time\":1700000000,\"nominal\":");
    fd = open(event_path, O_RDWR | O_APPEND);
    CHECK(fd >= 0, "open event log with a torn final JSON append");
    if (fd >= 0) {
        CHECK(recover_event_tail(fd, bad_path) == 0,
              "incomplete final event is quarantined before another append");
        close(fd);
    }
    fp = fopen(event_path, "r");
    int preserved_ok = fp && fgets(buffer, sizeof(buffer), fp) &&
        strcmp(buffer, "{\"id\":7,\"time\":1700000000,\"nominal\":500,\"pulsa\":1}\n") == 0 &&
        fgets(buffer, sizeof(buffer), fp) == NULL;
    if (fp) fclose(fp);
    CHECK(preserved_ok, "all complete prior events remain intact after tail recovery");

    memset(buffer, 0, sizeof(buffer));
    fp = fopen(bad_path, "r");
    int quarantine_ok = fp && fgets(buffer, sizeof(buffer), fp) &&
        strcmp(buffer, "{\"id\":8,\"time\":1700000000,\"nominal\":\n") == 0;
    if (fp) fclose(fp);
    CHECK(quarantine_ok, "torn event bytes are preserved in the bad-event quarantine");

    const char *overflow_id = "{\"id\":9223372036854775808,\"time\":1700000000,\"nominal\":500,\"pulsa\":1}";
    CHECK(!event_tail_is_complete(overflow_id, strlen(overflow_id)),
          "event ID above signed sequence range is rejected");

    unlink(event_path);
    unlink(bad_path);
}


static void test_durable_event_intent_recovery(Config *cfg)
{
    const char *event = "{\"id\":1,\"time\":1700000000,\"nominal\":500,\"pulsa\":1}\n";
    char line[256] = {0};
    FILE *fp;
    unlink(cfg->event_file); unlink(cfg->pending_file);
    unlink(cfg->intent_file); unlink(cfg->intent_temp_file);
    unlink(cfg->seq_file);
    write_sequence(cfg->seq_file, "0\n");
    CHECK(create_event_intent_locked(cfg, event) == 0,
          "event intent is durably published before queue append");
    CHECK(recover_event_intent_locked(cfg) == 0,
          "startup recovery replays the exact intent using its reserved ID");
    fp = fopen(cfg->event_file, "r");
    int ok = fp && fgets(line, sizeof(line), fp) && strcmp(line, event) == 0;
    if (fp) fclose(fp);
    CHECK(ok, "recovered event payload is byte-for-byte identical");
    CHECK(access(cfg->intent_file, F_OK) < 0 &&
          access(cfg->intent_temp_file, F_OK) < 0,
          "intent is removed only after event verification");

    unlink(cfg->event_file); unlink(cfg->intent_file);
    write_sequence(cfg->seq_file, "1\n");
    write_sequence(cfg->intent_temp_file, "{\"id\":2,");
    CHECK(recover_event_intent_locked(cfg) < 0,
          "truncated intent temp fails closed");
    CHECK(access(cfg->intent_temp_file, F_OK) == 0,
          "truncated intent temp is preserved for manual audit");
    unlink(cfg->intent_temp_file);
    unlink(cfg->event_file); unlink(cfg->bad_file); unlink(cfg->pending_file);
    unlink(cfg->intent_file); unlink(cfg->seq_file);
}


static void test_durable_event_intent_conflict_cases(Config *cfg)
{
    const char *event = "{\"id\":2,\"time\":1700000000,\"nominal\":500,\"pulsa\":1}\n";
    const char *conflict = "{\"id\":2,\"time\":1700000000,\"nominal\":1000,\"pulsa\":2}\n";
    struct stat st;

    unlink(cfg->event_file); unlink(cfg->pending_file);
    unlink(cfg->intent_file); unlink(cfg->intent_temp_file);
    write_sequence(cfg->seq_file, "2\n");
    write_sequence(cfg->intent_file, event);
    write_sequence(cfg->intent_temp_file, event);
    CHECK(recover_event_intent_locked(cfg) < 0,
          "simultaneous intent and temp files fail closed");
    CHECK(access(cfg->intent_file, F_OK) == 0 &&
          access(cfg->intent_temp_file, F_OK) == 0,
          "both intent records are preserved for manual audit");

    unlink(cfg->intent_temp_file); unlink(cfg->event_file);
    write_sequence(cfg->intent_file, event);
    write_sequence(cfg->event_file, conflict);
    CHECK(recover_event_intent_locked(cfg) < 0,
          "same event ID with a different payload fails closed");
    CHECK(access(cfg->intent_file, F_OK) == 0,
          "conflicting intent remains available for audit");

    unlink(cfg->event_file); unlink(cfg->pending_file);
    write_sequence(cfg->event_file, event);
    write_sequence(cfg->pending_file, event);
    CHECK(recover_event_intent_locked(cfg) < 0,
          "duplicate exact event across active and pending queues fails closed");
    CHECK(access(cfg->intent_file, F_OK) == 0,
          "duplicate-event intent is not discarded");

    unlink(cfg->event_file); unlink(cfg->pending_file);
    write_sequence(cfg->event_file,
                   "{\"id\":2,\"time\":1700000000,\"nominal\":500,\"pulsa\":1}");
    CHECK(recover_event_intent_locked(cfg) == 0,
          "complete event missing newline is repaired during intent recovery");
    FILE *fp = fopen(cfg->event_file, "r");
    char line[256] = {0};
    int repaired = fp && fgets(line, sizeof(line), fp) &&
                   strcmp(line, event) == 0;
    if (fp) fclose(fp);
    CHECK(repaired, "repaired event remains byte-exact and newline terminated");
    CHECK(access(cfg->intent_file, F_OK) < 0,
          "intent is cleared after repaired event is verified");

    unlink(cfg->event_file); unlink(cfg->intent_file);
    write_sequence(cfg->seq_file, "2\n");
    write_sequence("test-runtime/intent-target", event);
    CHECK(symlink("test-runtime/intent-target", cfg->intent_file) == 0,
          "create intent symlink fixture");
    CHECK(recover_event_intent_locked(cfg) < 0,
          "symlink at intent path fails closed");
    CHECK(lstat(cfg->intent_file, &st) == 0 && S_ISLNK(st.st_mode),
          "unsafe intent symlink is preserved, not followed or removed");

    unlink(cfg->intent_file); unlink(cfg->intent_temp_file);
    unlink(cfg->event_file); unlink(cfg->pending_file);
    unlink("test-runtime/intent-target");
}


static void test_durable_event_intent_post_append(Config *cfg)
{
    const char *active_event =
        "{\"id\":3,\"time\":1700000000,\"nominal\":500,\"pulsa\":1}\n";
    const char *pending_event =
        "{\"id\":4,\"time\":1700000000,\"nominal\":1000,\"pulsa\":2}\n";
    const char *reserved_event =
        "{\"id\":5,\"time\":1700000000,\"nominal\":500,\"pulsa\":1}\n";
    char line[256] = {0};
    FILE *fp;

    /* Crash after durable append but before intent unlink: do not append twice. */
    unlink(cfg->event_file); unlink(cfg->pending_file);
    unlink(cfg->intent_file); unlink(cfg->intent_temp_file);
    write_sequence(cfg->seq_file, "3\n");
    write_sequence(cfg->intent_file, active_event);
    write_sequence(cfg->event_file, active_event);
    CHECK(recover_event_intent_locked(cfg) == 0,
          "existing active event reconciles after post-append interruption");
    fp = fopen(cfg->event_file, "r");
    int active_once = fp && fgets(line, sizeof(line), fp) &&
                      strcmp(line, active_event) == 0 &&
                      fgets(line, sizeof(line), fp) == NULL;
    if (fp) fclose(fp);
    CHECK(active_once,
          "post-append recovery does not duplicate an already durable active event");
    CHECK(access(cfg->intent_file, F_OK) < 0,
          "post-append recovery clears intent only after finding the event");

    /* Event may already have been rotated into pending before the crash. */
    memset(line, 0, sizeof(line));
    unlink(cfg->event_file); unlink(cfg->pending_file);
    unlink(cfg->intent_file);
    write_sequence(cfg->seq_file, "4\n");
    write_sequence(cfg->intent_file, pending_event);
    write_sequence(cfg->pending_file, pending_event);
    CHECK(recover_event_intent_locked(cfg) == 0,
          "event already in pending reconciles without replay");
    fp = fopen(cfg->pending_file, "r");
    int pending_once = fp && fgets(line, sizeof(line), fp) &&
                       strcmp(line, pending_event) == 0 &&
                       fgets(line, sizeof(line), fp) == NULL;
    if (fp) fclose(fp);
    CHECK(pending_once,
          "pending event remains byte-exact and is not duplicated");
    CHECK(access(cfg->intent_file, F_OK) < 0,
          "pending-event recovery clears the durable intent");

    /* Crash after sequence rename but before the event append. */
    unlink(cfg->event_file); unlink(cfg->pending_file);
    unlink(cfg->intent_file);
    write_sequence(cfg->seq_file, "5\n");
    write_sequence(cfg->intent_file, reserved_event);
    CHECK(recover_event_intent_locked(cfg) == 0,
          "reserved sequence with missing event is replayed from intent");
    fp = fopen(cfg->event_file, "r");
    int reserved_once = fp && fgets(line, sizeof(line), fp) &&
                        strcmp(line, reserved_event) == 0 &&
                        fgets(line, sizeof(line), fp) == NULL;
    if (fp) fclose(fp);
    CHECK(reserved_once,
          "reserved-ID recovery writes exactly one canonical event");

    unlink(cfg->event_file); unlink(cfg->pending_file);
    unlink(cfg->intent_file); unlink(cfg->intent_temp_file);
}

int main(void)
{
    mkdir("test-runtime", 0700);
    CHECK(continue_pulse_loop(1, 0) == 1 &&
          continue_pulse_loop(0, 1) == 1 &&
          continue_pulse_loop(0, 0) == 0,
          "shutdown drains pending pulses but does not keep idle loop alive");
    test_serial_read_result();
    test_pulse_denomination();
    test_event_tail_recovery();

    Config cfg;
    config_default(&cfg);
    snprintf(cfg.seq_file, sizeof(cfg.seq_file),
             "test-runtime/koin-sequence.txt");
    snprintf(cfg.event_file, sizeof(cfg.event_file), "test-runtime/intent-events.log");
    snprintf(cfg.bad_file, sizeof(cfg.bad_file), "test-runtime/intent-events.bad");
    snprintf(cfg.pending_file, sizeof(cfg.pending_file), "test-runtime/intent-events.pending");
    snprintf(cfg.intent_file, sizeof(cfg.intent_file), "test-runtime/event.intent");
    snprintf(cfg.intent_temp_file, sizeof(cfg.intent_temp_file), "test-runtime/event.intent.tmp");
    mkdir("test-runtime", 0700);

    test_durable_event_intent_recovery(&cfg);
    test_durable_event_intent_conflict_cases(&cfg);
    test_durable_event_intent_post_append(&cfg);

    expect_sequence(&cfg, "123\n", 0, 123,
                    "single valid event ID is accepted");
    expect_sequence(&cfg, "123 \n\t", 0, 123,
                    "trailing whitespace is accepted");
    expect_sequence(&cfg, "123\n456\n", -1, 0,
                    "a second numeric record is rejected");
    expect_sequence(&cfg, "123xyz\n", -1, 0,
                    "non-whitespace suffix is rejected");
    expect_sequence(&cfg, "", -1, 0,
                    "empty sequence file is rejected");

    char sequence_target[] = "test-runtime/sequence-read-target";
    struct stat sequence_st;
    unlink(cfg.seq_file);
    write_sequence(sequence_target, "KEEP\\n");
    CHECK(symlink("sequence-read-target", cfg.seq_file) == 0,
          "prepare symlink at the sequence read path");
    long long symlink_id = -99;
    CHECK(baca_sequence(&cfg, &symlink_id) < 0,
          "sequence reader refuses a symlink instead of following it");
    FILE *sequence_target_fp = fopen(sequence_target, "r");
    char sequence_target_value[32] = {0};
    int sequence_target_ok = sequence_target_fp &&
        fgets(sequence_target_value, sizeof(sequence_target_value),
              sequence_target_fp) != NULL;
    if (sequence_target_fp) fclose(sequence_target_fp);
    CHECK(sequence_target_ok &&
          strcmp(sequence_target_value, "KEEP\\n") == 0,
          "sequence reader leaves symlink target unchanged");
    CHECK(lstat(cfg.seq_file, &sequence_st) == 0 &&
          S_ISLNK(sequence_st.st_mode),
          "sequence reader preserves rejected symlink");
    unlink(cfg.seq_file);
    CHECK(mkdir(cfg.seq_file, 0700) == 0,
          "prepare directory at the sequence read path");
    CHECK(baca_sequence(&cfg, &symlink_id) < 0,
          "sequence reader refuses a directory instead of reading it");
    CHECK(rmdir(cfg.seq_file) == 0,
          "remove isolated sequence read directory");
    unlink(sequence_target);

    char temp_path[256];
    char target_path[] = "test-runtime/sequence-temp-target";
    snprintf(temp_path, sizeof(temp_path), "%s.tmp", cfg.seq_file);

    write_sequence(cfg.seq_file, "123\n");
    write_sequence(temp_path, "partial");
    CHECK(simpan_sequence(&cfg, 124) == 0,
          "sequence writer recovers a stale regular temp after interrupted write");
    long long recovered_id = -1;
    CHECK(baca_sequence(&cfg, &recovered_id) == 0 && recovered_id == 124,
          "sequence update succeeds with the next ID after stale temp recovery");
    CHECK(access(temp_path, F_OK) < 0,
          "stale sequence temp is removed before the atomic replacement");

    write_sequence(target_path, "KEEP\\n");
    CHECK(symlink("sequence-temp-target", temp_path) == 0,
          "prepare symlink at the predictable sequence temporary path");
    CHECK(simpan_sequence(&cfg, 124) < 0,
          "sequence writer refuses a pre-existing temporary symlink");
    FILE *target = fopen(target_path, "r");
    char target_value[32] = {0};
    int target_ok = target && fgets(target_value, sizeof(target_value), target) != NULL;
    if (target) fclose(target);
    CHECK(target_ok && strcmp(target_value, "KEEP\\n") == 0,
          "sequence writer does not truncate the symlink target");
    CHECK(unlink(temp_path) == 0,
          "remove isolated sequence temporary symlink after test");
    CHECK(mkdir(temp_path, 0700) == 0,
          "prepare unexpected directory at the sequence temp path");
    CHECK(simpan_sequence(&cfg, 125) < 0,
          "sequence writer refuses an unexpected directory at the temp path");
    CHECK(rmdir(temp_path) == 0,
          "remove isolated unexpected sequence temp directory");
    unlink(target_path);

    unlink(target_path);

    snprintf(cfg.json_file, sizeof(cfg.json_file),
             "test-runtime/koin-status.json");
    char json_temp[256];
    snprintf(json_temp, sizeof(json_temp), "%s.tmp", cfg.json_file);
    char json_target[] = "test-runtime/json-temp-target";
    write_sequence(json_target, "KEEP\\n");
    CHECK(symlink("json-temp-target", json_temp) == 0,
          "prepare symlink at the predictable status JSON temporary path");
    simpan_json(&cfg);
    CHECK(access(json_temp, F_OK) == 0,
          "status JSON writer preserves the unexpected temporary symlink");
    FILE *json_target_fp = fopen(json_target, "r");
    char json_target_value[32] = {0};
    int json_target_ok = json_target_fp &&
        fgets(json_target_value, sizeof(json_target_value), json_target_fp) != NULL;
    if (json_target_fp) fclose(json_target_fp);
    CHECK(json_target_ok && strcmp(json_target_value, "KEEP\\n") == 0,
          "status JSON writer does not truncate a symlink target");
    CHECK(unlink(json_temp) == 0,
          "remove isolated status JSON temporary symlink after test");
    unlink(json_target);

    unlink(cfg.seq_file);
    long long id = -99;
    int result = baca_sequence(&cfg, &id);
    CHECK(result < 0,
          "missing sequence file fails closed instead of reusing event ID zero");

    unlink(cfg.seq_file);
    if (failures) {
        fprintf(stderr, "%d sequence test(s) failed.\n", failures);
        return 1;
    }
    printf("All sequence tests passed.\n");
    return 0;
}
