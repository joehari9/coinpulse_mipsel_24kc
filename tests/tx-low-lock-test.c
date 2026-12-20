#define _DEFAULT_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LIFECYCLE_LOCK_FILE "test-runtime/tx_low.lifecycle.lock"
#define main tx_low_program_main
#include "../tx_low.c"
#undef main

static int failures;

#define CHECK(expr, label) do { \
    if (!(expr)) { \
        fprintf(stderr, "FAIL: %s (line %d)\n", label, __LINE__); \
        failures++; \
    } else { \
        printf("PASS: %s\n", label); \
    } \
} while (0)

static void test_lifecycle_lock_rejects_unsafe_paths(void)
{
    const char *target = "test-runtime/lifecycle-lock-target";
    int fd;

    (void)unlink(LIFECYCLE_LOCK_FILE);
    (void)unlink(target);
    {
        FILE *fp = fopen(target, "w");
        CHECK(fp != NULL, "create lifecycle-lock symlink target");
        if (fp) {
            fputs("KEEP\\n", fp);
            fclose(fp);
        }
    }

    CHECK(symlink(target, LIFECYCLE_LOCK_FILE) == 0,
          "create symlink at lifecycle-lock path");
    fd = acquire_lifecycle_lock();
    CHECK(fd < 0,
          "lifecycle lock refuses a symlink path");
    if (fd >= 0)
        release_lifecycle_lock(fd);
    CHECK(access(target, F_OK) == 0,
          "lifecycle-lock symlink target remains present");

    (void)unlink(LIFECYCLE_LOCK_FILE);
    CHECK(mkdir(LIFECYCLE_LOCK_FILE, 0700) == 0,
          "create directory at lifecycle-lock path");
    fd = acquire_lifecycle_lock();
    CHECK(fd < 0,
          "lifecycle lock refuses a directory path");
    if (fd >= 0)
        release_lifecycle_lock(fd);

    (void)rmdir(LIFECYCLE_LOCK_FILE);
    (void)unlink(target);
}

int main(void)
{
    int signal_pipe[2];
    int parent_lock;
    pid_t child;
    int status = 0;
    struct timespec pause = {0, 150000000L};
    char byte;
    const char *marker = "test-runtime/tx_low-lock-acquired";

    if (mkdir("test-runtime", 0700) < 0 && errno != EEXIST) {
        perror("mkdir");
        return 2;
    }

    test_lifecycle_lock_rejects_unsafe_paths();
    parent_lock = acquire_lifecycle_lock();
    CHECK(parent_lock >= 0, "parent acquires lifecycle lock");
    if (parent_lock < 0)
        return 2;

    if (pipe(signal_pipe) < 0) {
        perror("pipe");
        release_lifecycle_lock(parent_lock);
        return 2;
    }

    child = fork();
    if (child < 0) {
        perror("fork");
        release_lifecycle_lock(parent_lock);
        close(signal_pipe[0]);
        close(signal_pipe[1]);
        return 2;
    }

    if (child == 0) {
        int child_lock;
        int fd;
        close(signal_pipe[0]);
        byte = 'R';
        if (write(signal_pipe[1], &byte, 1) != 1)
            _exit(3);
        close(signal_pipe[1]);

        child_lock = acquire_lifecycle_lock();
        if (child_lock < 0)
            _exit(4);

        fd = open(marker, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd < 0)
            _exit(5);
        if (write(fd, "locked\n", 7) != 7) {
            close(fd);
            _exit(6);
        }
        close(fd);
        release_lifecycle_lock(child_lock);
        _exit(0);
    }

    close(signal_pipe[1]);
    CHECK(read(signal_pipe[0], &byte, 1) == 1 && byte == 'R',
          "child announces it is about to acquire the same lock");
    close(signal_pipe[0]);

    nanosleep(&pause, NULL);
    CHECK(access(marker, F_OK) < 0 && errno == ENOENT,
          "second process remains blocked while first holds lifecycle lock");

    release_lifecycle_lock(parent_lock);
    CHECK(waitpid(child, &status, 0) == child,
          "child process exits after lock is released");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "waiting process acquires lifecycle lock successfully");
    CHECK(access(marker, F_OK) == 0,
          "second process enters critical section only after release");

    (void)unlink(marker);
    (void)unlink(LIFECYCLE_LOCK_FILE);

    if (failures) {
        fprintf(stderr, "%d TX_LOW lock test(s) failed.\n", failures);
        return 1;
    }

    puts("All TX_LOW lifecycle lock tests passed.");
    return 0;
}
