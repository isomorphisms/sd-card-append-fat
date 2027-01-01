#define _POSIX_C_SOURCE 200809L
#include "../lib/appendfat_arena.h"

#include <assert.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

enum { DATA = 1, POINTER, DIRECTORY };
static int fail_sync;
static int exit_at_fault;
static int data_fd = -1;
static int sync_count;
int __real_fsync(int fd);

int __wrap_fsync(int fd)
{
    if (data_fd < 0)
        return __real_fsync(fd);
    ++sync_count;
    assert(sync_count <= DIRECTORY);
    assert((fd == data_fd) == (sync_count == DATA));
    {
        struct stat info;
        assert(fstat(fd, &info) == 0);
        assert(sync_count == DIRECTORY ? S_ISDIR(info.st_mode) : S_ISREG(info.st_mode));
    }
    if (sync_count == fail_sync) {
        if (exit_at_fault)
            _exit(100 + sync_count);
        errno = EIO;
        return -1;
    }
    return __real_fsync(fd);
}

static void expect_prefix(appendfat_arena *arena, const char *expected)
{
    char data[8];
    size_t n;
    assert(appendfat_arena_read(arena, 0, data, sizeof(data), &n) == 0);
    assert(n == strlen(expected) && memcmp(data, expected, n) == 0);
}

/* The visible length after rename may exceed the last confirmed end.
 * Read the actual sidecar without releasing the writer's lock. */
static void expect_visible(const appendfat_arena *arena, char digit)
{
    char content[3];
    int fd = open(arena->used_path, O_RDONLY);
    assert(fd >= 0 && read(fd, content, sizeof(content)) == 2);
    assert(content[0] == digit && content[1] == '\n');
    assert(close(fd) == 0);
}

static void fail_commit(appendfat_arena *arena, int stage, int retry)
{
    int pending = retry || stage == DIRECTORY;
    char data[8];
    size_t n;

    sync_count = 0;
    fail_sync = stage;
    assert(appendfat_arena_commit(arena) == -1 && errno == EIO);
    assert(sync_count == stage);
    assert(appendfat_arena_committed(arena) == 1);
    assert(appendfat_arena_cursor(arena) == 2);
    expect_visible(arena, pending ? '2' : '1');
    fprintf(stderr, "EIO sync=%d retry=%d confirmed=1 cursor=2 visible=%d\n",
            stage, retry, pending ? 2 : 1);
    appendfat_arena_discard_uncommitted(arena);
    assert(appendfat_arena_committed(arena) == 1);
    expect_visible(arena, pending ? '2' : '1');
    if (pending) {
        assert(appendfat_arena_cursor(arena) == 2);
        assert(appendfat_arena_read(arena, 0, data, sizeof(data), &n) == -1 && errno == EIO);
        assert(appendfat_arena_append(arena, "C", 1) == -1 && errno == EIO);
    } else {
        assert(appendfat_arena_cursor(arena) == 1);
        expect_prefix(arena, "A");
    }
}

static void publish(const char *path, int stage, int retry, int stop)
{
    appendfat_arena arena;
    int pending = retry || stage == DIRECTORY;
    const char *expected = pending ? "AB" : "A";

    assert(appendfat_arena_create(path, 64) == 0);
    assert(appendfat_arena_open(&arena, path, 1) == 0);
    data_fd = arena.arena_fd;
    assert(appendfat_arena_append(&arena, "A", 1) == 0);
    assert(appendfat_arena_commit(&arena) == 0 && sync_count == 3);
    assert(appendfat_arena_append(&arena, "B", 1) == 0);
    expect_visible(&arena, '1');
    if (retry)
        fail_commit(&arena, DIRECTORY, 0);
    exit_at_fault = stop;
    fail_commit(&arena, stage, retry);
    sync_count = 0;
    fail_sync = 0;
    assert(appendfat_arena_commit(&arena) == 0);
    assert(sync_count == (pending ? 3 : 0));
    assert(appendfat_arena_committed(&arena) == strlen(expected));
    expect_visible(&arena, pending ? '2' : '1');
    expect_prefix(&arena, expected);
    fprintf(stderr, "recovery syncs=%d confirmed=%zu visible=%zu retained=%s\n",
            sync_count, strlen(expected), strlen(expected), expected);
    sync_count = 0;
    assert(appendfat_arena_commit(&arena) == 0 && sync_count == 0);
    assert(appendfat_arena_append(&arena, "C", 1) == 0);
    expect_prefix(&arena, expected);
    appendfat_arena_close(&arena);
}

/* A second writer run exits inside fsync, without library cleanup. The
 * parent owns no writer descriptors and reopens only after the writer exits.
 * This tests process restart and visibility, not power-loss durability. */
static void check_publication(const char *base, int stage, int retry, int stop)
{
    char path[4096];
    appendfat_arena reader;
    int status;
    pid_t child;
    const char *expected = retry || stage == DIRECTORY ? "AB" : "A";
    int n = snprintf(path, sizeof(path), "%s.%d.%d.%d", base, stage, retry, stop);
    assert(n > 0 && (size_t)n < sizeof(path));
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        publish(path, stage, retry, stop);
        _exit(0);
    }
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == (stop ? 100 + stage : 0));
    assert(appendfat_arena_open(&reader, path, 0) == 0);
    expect_prefix(&reader, expected);
    appendfat_arena_close(&reader);
    printf("sync=%d prior_directory_error=%d writer_exit=%d reopened=%s\n",
           stage, retry, stop, expected);
    fflush(stdout);
}

/* Use only a new arena in the test's private temporary directory. */
static void check_backing_files(const char *base)
{
    char path[4096], backing[4096], saved[4096];
    appendfat_arena arena;
    const char hidden_suffix[] = "1\0x\n";
    const char *suffixes[] = {"", ".used", ".lock", NULL};
    const char *invalid[] = {"", "\n", "1", "-0\n", "+1\n", " 1\n", "1\n2\n",
                             "1\n\n", "65\n", "18446744073709551616\n",
                             "0000000000000000x1\n", "00000000000000001 \n",
                             hidden_suffix, NULL};
    int n = snprintf(path, sizeof(path), "%s.validation", base);
    assert(n > 0 && (size_t)n < sizeof(path));
    n = snprintf(saved, sizeof(saved), "%s.saved", path);
    assert(n > 0 && (size_t)n < sizeof(saved));
    assert(appendfat_arena_create(path, 64) == 0);
    for (size_t i = 0; suffixes[i] != NULL; ++i) {
        n = snprintf(backing, sizeof(backing), "%s%s", path, suffixes[i]);
        assert(n > 0 && (size_t)n < sizeof(backing));
        assert(link(backing, saved) == 0);
        assert(appendfat_arena_open(&arena, path, 1) == -1);
        assert(unlink(backing) == 0);
        assert(symlink(saved, backing) == 0);
        assert(appendfat_arena_open(&arena, path, 0) == -1);
        assert(unlink(backing) == 0);
        assert(mkfifo(backing, 0600) == 0);
        alarm(5);
        assert(appendfat_arena_open(&arena, path, 0) == -1);
        alarm(0);
        assert(unlink(backing) == 0);
        assert(rename(saved, backing) == 0);
        assert(appendfat_arena_open(&arena, path, 0) == 0);
        appendfat_arena_close(&arena);
    }
    n = snprintf(backing, sizeof(backing), "%s.used", path);
    assert(n > 0 && (size_t)n < sizeof(backing));
    for (size_t i = 0; invalid[i] != NULL; ++i) {
        const char *content = invalid[i];
        size_t length = content == hidden_suffix ? sizeof(hidden_suffix) - 1U
                                                 : strlen(content);
        int fd = open(backing, O_WRONLY | O_TRUNC);
        assert(fd >= 0 && write(fd, content, length) == (ssize_t)length);
        assert(close(fd) == 0);
        assert(appendfat_arena_open(&arena, path, 1) == -1);
    }
    puts("arena backing and cursor validation: PASS");
}

int main(int argc, char **argv)
{
    appendfat_arena arena;
    unsigned char bytes[16];
    size_t count;
    int fd;
    uint64_t capacity;

    assert(argc == 2);
    check_backing_files(argv[1]);
    assert(appendfat_arena_create(argv[1], 4096) == 0);

    assert(appendfat_arena_open(&arena, argv[1], 1) == 0);
    assert(appendfat_arena_append(&arena, "alpha", 5) == 0);
    assert(appendfat_arena_cursor(&arena) == 5);
    assert(appendfat_arena_committed(&arena) == 0);
    appendfat_arena_close(&arena);

    /* Uncommitted bytes do not advance the durable pointer. */
    assert(appendfat_arena_open(&arena, argv[1], 1) == 0);
    assert(appendfat_arena_cursor(&arena) == 0);
    assert(appendfat_arena_append(&arena, "beta", 4) == 0);
    assert(appendfat_arena_commit(&arena) == 0);
    assert(appendfat_arena_committed(&arena) == 4);

    memset(bytes, 0, sizeof(bytes));
    assert(appendfat_arena_read(&arena, 0, bytes,
                                sizeof(bytes), &count) == 0);
    assert(count == 4);
    assert(memcmp(bytes, "beta", 4) == 0);
    appendfat_arena_close(&arena);

    for (int retry = 0; retry <= 1; ++retry)
        for (int stage = DATA; stage <= DIRECTORY; ++stage)
            for (int stop = 0; stop <= 1; ++stop)
                check_publication(argv[1], stage, retry, stop);

    /* Consumers with their own journal can use only reserve-ahead. */
    fd = open(argv[1], O_RDWR);
    assert(fd >= 0);
    assert(appendfat_arena_reserve_fd(fd, 4096, 4097, 4096,
                                      &capacity) == 0);
    assert(capacity == 8192);
    close(fd);

    puts("appendfat_arena library tests: PASS");
    return 0;
}
