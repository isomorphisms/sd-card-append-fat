#include "../lib/appendfat_arena.h"

#include <assert.h>
#include <errno.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int fail_sync;
static int sync_count;
int __real_fsync(int fd);

int __wrap_fsync(int fd)
{
    if (++sync_count == fail_sync) {
        struct stat info;
        assert(fstat(fd, &info) == 0);
        assert(!!S_ISDIR(info.st_mode) == (fail_sync == 3));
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

static void check_publication(const char *path)
{
    appendfat_arena arena;
    char data[8];
    size_t n;
    int stage;

    assert(appendfat_arena_open(&arena, path, 1) == 0);
    for (stage = 1; stage <= 3; ++stage) {
        assert(appendfat_arena_append(&arena, "B", 1) == 0);
        sync_count = 0;
        fail_sync = stage;
        assert(appendfat_arena_commit(&arena) == -1);
        assert(sync_count == stage);
        appendfat_arena_discard_uncommitted(&arena);
        if (stage <= 2) {
            expect_prefix(&arena, "beta");
            assert(appendfat_arena_cursor(&arena) == 4);
            continue;
        }
        assert(appendfat_arena_cursor(&arena) == 5);
        assert(appendfat_arena_read(&arena, 0, data, sizeof(data), &n) == -1);
        assert(errno == EIO);
        assert(appendfat_arena_append(&arena, "C", 1) == -1 && errno == EIO);
        /* Failing earlier in a retry must not forget the first rename. */
        sync_count = 0;
        fail_sync = 1;
        assert(appendfat_arena_commit(&arena) == -1);
        appendfat_arena_discard_uncommitted(&arena);
        assert(appendfat_arena_append(&arena, "C", 1) == -1 && errno == EIO);
    }
    sync_count = 0;
    fail_sync = 0;
    assert(appendfat_arena_commit(&arena) == 0 && sync_count == 3);
    expect_prefix(&arena, "betaB");
    assert(appendfat_arena_append(&arena, "C", 1) == 0);
    expect_prefix(&arena, "betaB");
    appendfat_arena_close(&arena);
    assert(appendfat_arena_open(&arena, path, 0) == 0);
    expect_prefix(&arena, "betaB");
    appendfat_arena_close(&arena);
}

int main(int argc, char **argv)
{
    appendfat_arena arena;
    unsigned char bytes[16];
    size_t count;
    int fd;
    uint64_t capacity;

    assert(argc == 2);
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

    check_publication(argv[1]);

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
