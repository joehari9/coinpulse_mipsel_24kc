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
#define PID_FILE "test-runtime/tx_low.pid"
#define READY_FILE "test-runtime/tx_low.ready"
static int test_ioctl_result;
static unsigned long test_ioctl_request;
static int test_tx_low_ioctl(int fd, unsigned long request);
static long test_pidfd_open_call(pid_t pid, unsigned int flags);
static long test_pidfd_send_signal_call(int pidfd, int sig);
static pid_t test_pidfd_target;
static unsigned int test_pidfd_flags;
static int test_pidfd_signal;
static int test_pidfd_open_errno;
static int test_pidfd_send_errno;
static int test_pidfd_send_calls;
static int test_pidfd_fd_valid;
static int test_pidfd_last_fd = -1;
#define TX_LOW_IOCTL_CALL test_tx_low_ioctl
#define TX_LOW_PIDFD_OPEN_CALL test_pidfd_open_call
#define TX_LOW_PIDFD_SEND_SIGNAL_CALL test_pidfd_send_signal_call
#define main tx_low_program_main
#include "../tx_low.c"
#undef main

static int test_tx_low_ioctl(int fd, unsigned long request)
{
    (void)fd;
    test_ioctl_request = request;
    if (test_ioctl_result < 0)
        errno = EIO;
    return test_ioctl_result;
}
static long test_pidfd_open_call(pid_t pid, unsigned int flags)
{
    int fd;
    test_pidfd_target = pid;
    test_pidfd_flags = flags;
    if (test_pidfd_open_errno) {
        errno = test_pidfd_open_errno;
        return -1;
    }
    fd = open("/dev/null", O_RDONLY);
    test_pidfd_last_fd = fd;
    return (long)fd;
}

static long test_pidfd_send_signal_call(int pidfd, int sig)
{
    test_pidfd_fd_valid = (fcntl(pidfd, F_GETFD) >= 0);
    test_pidfd_signal = sig;
    test_pidfd_send_calls++;
    if (test_pidfd_send_errno) {
        errno = test_pidfd_send_errno;
        return -1;
    }
    return 0;
}

static int failures;

#define CHECK(expr, label) do { \
    if (!(expr)) { \
        fprintf(stderr, "FAIL: %s (line %d)\n", label, __LINE__); \
        failures++; \
    } else { \
        printf("PASS: %s\n", label); \
    } \
} while (0)

static void write_ready_marker_for_current_process(void)
{
    FILE *fp = fopen(READY_FILE, "w");
    CHECK(fp != NULL, "create simulated TX_LOW READY marker");
    if (fp) {
        fprintf(fp, "%ld\n", (long)getpid());
        CHECK(fclose(fp) == 0, "close simulated TX_LOW READY marker");
    }
}

static void write_pid_marker(const char *path, pid_t pid)
{
    FILE *fp = fopen(path, "w");
    CHECK(fp != NULL, "create simulated TX_LOW PID marker");
    if (fp) {
        fprintf(fp, "%ld\n", (long)pid);
        CHECK(fclose(fp) == 0, "close simulated TX_LOW PID marker");
    }
}

static void test_wait_helper_handles_signal_during_wait(void)
{
    pid_t child;
    int status;
    struct timespec pause = {0, 100000000L};

    CHECK(install_signal_handlers() == 0,
          "install TX_LOW signal handlers for wait test");
    stop_requested = 0;
    restart_requested = 0;

    child = fork();
    CHECK(child >= 0, "fork signal-during-wait fixture");
    if (child < 0)
        return;

    if (child == 0) {
        nanosleep(&pause, NULL);
        if (kill(getppid(), SIGUSR1) < 0)
            _exit(2);
        _exit(0);
    }

    CHECK(wait_for_signal_or_tick() == 1,
          "pselect wait returns promptly when SIGUSR1 arrives");
    CHECK(restart_requested,
          "SIGUSR1 received during wait sets restart request flag");
    CHECK(waitpid(child, &status, 0) == child,
          "wait for signal-during-wait fixture");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "signal-during-wait fixture exits successfully");

    restart_requested = 0;
    stop_requested = 0;

    child = fork();
    CHECK(child >= 0, "fork SIGTERM-during-wait fixture");
    if (child < 0)
        return;

    if (child == 0) {
        nanosleep(&pause, NULL);
        if (kill(getppid(), SIGTERM) < 0)
            _exit(2);
        _exit(0);
    }

    CHECK(wait_for_signal_or_tick() == 1,
          "pselect wait returns promptly when SIGTERM arrives");
    CHECK(stop_requested,
          "SIGTERM received during wait sets stop request flag");
    CHECK(waitpid(child, &status, 0) == child,
          "wait for SIGTERM-during-wait fixture");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "SIGTERM-during-wait fixture exits successfully");

    stop_requested = 0;
    restart_requested = 1;
    CHECK(wait_for_signal_or_tick() == 1,
          "wait helper detects a restart request already pending");
    restart_requested = 0;

    CHECK(wait_for_signal_or_tick() == 0,
          "wait helper reports a normal one-second timer tick");
}

static void test_readiness_requires_matching_worker_markers(void)
{
    (void)unlink(PID_FILE);
    (void)unlink(READY_FILE);

    write_pid_marker(PID_FILE, getpid());
    write_pid_marker(READY_FILE, getpid());
    CHECK(tx_low_is_ready(),
          "TX_LOW readiness accepts matching current-process markers");

    write_pid_marker(READY_FILE, getpid() + 1);
    CHECK(!tx_low_is_ready(),
          "TX_LOW readiness rejects mismatched PID and READY markers");

    (void)unlink(READY_FILE);
    CHECK(!tx_low_is_ready(),
          "TX_LOW readiness rejects a missing READY marker");

    (void)unlink(PID_FILE);
}

static void test_break_clear_controls_ready_marker(void)
{
    (void)unlink(READY_FILE);
    write_ready_marker_for_current_process();

    test_ioctl_result = -1;
    CHECK(clear_break_and_remove_ready(-1) < 0,
          "failed TIOCCBRK reports shutdown failure");
    CHECK(test_ioctl_request == TIOCCBRK,
          "shutdown requests TIOCCBRK");
    CHECK(read_ready_pid() == (int)getpid(),
          "failed TIOCCBRK preserves READY marker");

    test_ioctl_result = 0;
    CHECK(clear_break_and_remove_ready(-1) == 0,
          "successful TIOCCBRK completes shutdown cleanup");
    CHECK(access(READY_FILE, F_OK) < 0 && errno == ENOENT,
          "successful TIOCCBRK removes READY marker");

    CHECK(mkdir(READY_FILE, 0700) == 0,
          "create invalid READY object for cleanup failure test");
    test_ioctl_result = 0;
    CHECK(clear_break_and_remove_ready(-1) < 0,
          "READY marker cleanup failure reports shutdown failure");
    CHECK(access(READY_FILE, F_OK) == 0,
          "failed READY cleanup preserves the unsafe marker");
    CHECK(rmdir(READY_FILE) == 0,
          "remove simulated invalid READY object");
}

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


static void test_restart_record_rejects_symlinks(void)
{
    const char *target = "test-runtime/restart-record-target";
    const char *link_path = "test-runtime/restart-record-link";
    const char *tmp_target = "test-runtime/restart-tmp-target";
    const char *tmp_link = "test-runtime/restart-tmp-link";
    pid_t pid = 0;
    unsigned long seq = 0;
    FILE *fp;

    (void)unlink(target);
    (void)unlink(link_path);
    fp = fopen(target, "w");
    CHECK(fp != NULL, "create restart-record symlink target");
    if (fp) {
        fputs("123 7\\n", fp);
        fclose(fp);
    }
    CHECK(symlink(target, link_path) == 0,
          "create restart-record symlink");
    CHECK(read_restart_record(link_path, &pid, &seq) < 0,
          "restart-record reader refuses symlink");
    CHECK(access(target, F_OK) == 0,
          "restart-record symlink target remains present");

    (void)unlink(tmp_target);
    (void)unlink(tmp_link);
    fp = fopen(tmp_target, "w");
    CHECK(fp != NULL, "create restart temporary-file symlink target");
    if (fp) {
        fputs("KEEP\\n", fp);
        fclose(fp);
    }
    CHECK(symlink(tmp_target, tmp_link) == 0,
          "create restart temporary-file symlink");
    CHECK(write_restart_record("test-runtime/restart-record-output",
                               tmp_link, 123, 8) < 0,
          "restart-record writer refuses symlink temporary path");
    CHECK(access(tmp_target, F_OK) == 0,
          "restart temporary symlink target remains present");

    (void)unlink(link_path);
    (void)unlink(target);
    (void)unlink(tmp_link);
    (void)unlink(tmp_target);
    (void)unlink("test-runtime/restart-record-output");
}


static void test_process_identity_uses_executable_inode(void)
{
    pid_t child;
    int status;
    struct timespec pause = {0, 150000000L};

    CHECK(process_is_tx_low(getpid()),
          "current test process matches its own executable identity");

    child = fork();
    CHECK(child >= 0, "fork unrelated executable identity test");
    if (child < 0)
        return;

    if (child == 0) {
        execl("/bin/sleep", "tx_low", "2", (char *)NULL);
        _exit(127);
    }

    nanosleep(&pause, NULL);
    CHECK(!process_is_tx_low(child),
          "different executable is rejected even with tx_low argv name");

    CHECK(waitpid(child, &status, 0) == child,
          "wait for unrelated executable identity child");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "unrelated executable identity fixture execs successfully");
}


static void test_path_is_absent_rejects_dangling_symlinks(void)
{
    const char *missing = "test-runtime/path-that-is-absent";
    const char *target = "test-runtime/dangling-target";
    const char *link_path = "test-runtime/dangling-link";
    FILE *fp;

    (void)unlink(missing);
    (void)unlink(target);
    (void)unlink(link_path);

    CHECK(path_is_absent(missing) == 1,
          "path check recognizes a genuinely absent path");

    fp = fopen(target, "w");
    CHECK(fp != NULL, "create target for dangling-symlink test");
    if (fp)
        fclose(fp);

    CHECK(path_is_absent(target) == 0,
          "path check recognizes an existing regular file");
    CHECK(symlink("test-runtime/nonexistent-target", link_path) == 0,
          "create dangling symlink");
    CHECK(path_is_absent(link_path) == 0,
          "path check treats dangling symlink as an existing object");

    (void)unlink(link_path);
    (void)unlink(target);
}


static void test_pid_ready_reader_rejects_unsafe_paths(void)
{
    const char *target = "test-runtime/pid-reader-target";
    const char *link_path = "test-runtime/pid-reader-link";
    const char *dir_path = "test-runtime/pid-reader-directory";
    FILE *fp;

    (void)unlink(target);
    (void)unlink(link_path);
    (void)rmdir(dir_path);
    fp = fopen(target, "w");
    CHECK(fp != NULL, "create PID/READY reader target");
    if (fp) {
        fputs("1234\n", fp);
        fclose(fp);
    }

    CHECK(read_numeric_pid_file(target) == 1234,
          "PID/READY reader accepts a valid regular file");
    CHECK(symlink(target, link_path) == 0,
          "create PID/READY reader symlink");
    CHECK(read_numeric_pid_file(link_path) < 0,
          "PID/READY reader refuses symlink paths");
    CHECK(access(target, F_OK) == 0,
          "PID/READY reader leaves symlink target untouched");

    CHECK(mkdir(dir_path, 0700) == 0,
          "create directory at PID/READY reader path");
    CHECK(read_numeric_pid_file(dir_path) < 0,
          "PID/READY reader refuses directory paths");

    (void)unlink(link_path);
    (void)unlink(target);
    (void)rmdir(dir_path);
}

static void test_pidfd_signal_fails_closed(void)
{
    (void)unlink(PID_FILE);
    (void)unlink(READY_FILE);
    write_pid_marker(PID_FILE, getpid());
    write_pid_marker(READY_FILE, getpid());

    test_pidfd_open_errno = 0;
    test_pidfd_send_errno = 0;
    test_pidfd_send_calls = 0;
    CHECK(signal_tx_low_process(getpid(), SIGUSR1) == 0,
          "pidfd signaling accepts the validated TX_LOW process");
    CHECK(test_pidfd_fd_valid,
          "pidfd fixture remains open during signal delivery");
    CHECK(test_pidfd_target == getpid() && test_pidfd_flags == 0U,
          "pidfd_open receives the expected PID and flags");
    CHECK(test_pidfd_signal == SIGUSR1 && test_pidfd_send_calls == 1,
          "pidfd_send_signal receives the requested signal");
    errno = 0;
    CHECK(fcntl(test_pidfd_last_fd, F_GETFD) < 0 && errno == EBADF,
          "pidfd descriptor closes after successful signal delivery");

    test_pidfd_open_errno = ENOSYS;
    test_pidfd_send_calls = 0;
    CHECK(signal_tx_low_process(getpid(), SIGTERM) < 0 && errno == ENOSYS,
          "missing pidfd_open support fails closed");
    CHECK(test_pidfd_send_calls == 0,
          "failed pidfd_open never attempts signal delivery");

    test_pidfd_open_errno = 0;
    test_pidfd_send_errno = EPERM;
    test_pidfd_send_calls = 0;
    CHECK(signal_tx_low_process(getpid(), SIGTERM) < 0 && errno == EPERM,
          "pidfd_send_signal failure is propagated");
    CHECK(test_pidfd_send_calls == 1,
          "pidfd signal failure does not trigger a fallback");
    errno = 0;
    CHECK(fcntl(test_pidfd_last_fd, F_GETFD) < 0 && errno == EBADF,
          "pidfd descriptor closes after failed signal delivery");

    test_pidfd_send_errno = 0;
    write_pid_marker(READY_FILE, getpid() + 1);
    test_pidfd_send_calls = 0;
    CHECK(signal_tx_low_process(getpid(), SIGTERM) < 0 && errno == ESTALE,
          "changed READY identity rejects pidfd signal");
    CHECK(test_pidfd_send_calls == 0,
          "identity mismatch prevents pidfd signal delivery");
    errno = 0;
    CHECK(fcntl(test_pidfd_last_fd, F_GETFD) < 0 && errno == EBADF,
          "pidfd descriptor closes after identity mismatch");

    (void)unlink(PID_FILE);
    (void)unlink(READY_FILE);
    test_pidfd_open_errno = 0;
    test_pidfd_send_errno = 0;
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


    test_pidfd_signal_fails_closed();
    test_wait_helper_handles_signal_during_wait();
    test_readiness_requires_matching_worker_markers();
    test_break_clear_controls_ready_marker();
    test_lifecycle_lock_rejects_unsafe_paths();
    test_process_identity_uses_executable_inode();
    test_path_is_absent_rejects_dangling_symlinks();
    test_pid_ready_reader_rejects_unsafe_paths();
    test_restart_record_rejects_symlinks();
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
