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

int main(void)
{
    Config cfg;
    config_default(&cfg);
    snprintf(cfg.seq_file, sizeof(cfg.seq_file),
             "test-runtime/koin-sequence.txt");
    mkdir("test-runtime", 0700);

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

    char temp_path[256];
    char target_path[] = "test-runtime/sequence-temp-target";
    snprintf(temp_path, sizeof(temp_path), "%s.tmp", cfg.seq_file);

    write_sequence(cfg.seq_file, "123\\n");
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
