#define _POSIX_C_SOURCE 200809L
#include "../lib/appendfat_arena.h"
#include "../macos/fskit/AppendFATFSKitExtension/AppendFATBridge.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test, label) do { if (!(test)) { fprintf(stderr, "FAIL: %s\n", label); return 1; } } while (0)

enum { DATA = 1, POINTER, DIRECTORY };
enum { UNCHANGED, OLD_END, WRONG_TAIL };
static const char *backing_path;
static char used_path[4096], lock_path[4096];
static int fail_first, fail_again, change, sync_count;
static size_t tail_length;

/* Only the scratch arena's copy of fsync is redirected here. */
int appendfat_test_fsync(int fd)
{
    if (fail_first != 0) {
        struct stat backing, current;
        int stage = ++sync_count;
        int contender = open(lock_path, O_RDWR);
        assert(contender >= 0);
        assert(flock(contender, LOCK_EX | LOCK_NB) < 0 && errno == EWOULDBLOCK);
        assert(close(contender) == 0);
        assert(stage <= 2 * DIRECTORY);
        if (stage > DIRECTORY)
            stage -= DIRECTORY;
        assert(stat(backing_path, &backing) == 0 && fstat(fd, &current) == 0);
        assert(stage == DIRECTORY ? S_ISDIR(current.st_mode) : S_ISREG(current.st_mode));
        assert((backing.st_dev == current.st_dev && backing.st_ino == current.st_ino)
               == (stage == DATA));

        if (sync_count == fail_first ||
            (fail_again != 0 && sync_count == DIRECTORY + fail_again)) {
            /* Model a disagreement with the observation expected after
             * rename. Touch only files newly created by this test case. */
            if (change != UNCHANGED) {
                int target = open(change == OLD_END ? used_path : backing_path, O_WRONLY);
                assert(stage == DIRECTORY && target >= 0);
                if (change == OLD_END)
                    assert(pwrite(target, "1\n", 2, 0) == 2);
                else
                    assert(pwrite(target, "C", 1, (off_t)tail_length) == 1);
                assert(close(target) == 0);
            }
            errno = EIO;
            return -1;
        }
    }
    return fsync(fd);
}

static void check_fault(const char *path, int first, int again, int mismatch)
{
    unsigned char tail[4097], data[sizeof(tail) + 2];
    size_t count = 0;
    uint64_t end = 0;
    int uncertain = -1;
    int code;
    int n;

    /* One byte for A/B tests, and a late mismatch beyond the first block. */
    tail_length = mismatch == WRONG_TAIL ? sizeof(tail) : 1;
    memset(tail, 'B', tail_length);
    backing_path = path;
    n = snprintf(used_path, sizeof(used_path), "%s.used", path);
    assert(n > 0 && (size_t)n < sizeof(used_path));
    n = snprintf(lock_path, sizeof(lock_path), "%s.lock", path);
    assert(n > 0 && (size_t)n < sizeof(lock_path));
    assert(appendfat_arena_create(path, sizeof(data)) == 0);
    assert(appendfat_fskit_append(path, 0, "A", 1, &end, &uncertain) == 0);
    assert(end == 1 && uncertain == 0);
    end = UINT64_MAX;
    sync_count = 0;
    fail_first = first;
    fail_again = again;
    change = mismatch;
    code = appendfat_fskit_append(path, 1, tail, tail_length, &end, &uncertain);
    fail_first = 0;

    if (first < DIRECTORY) {
        /* Failure before rename: A remains visible and B can be resubmitted. */
        assert(code == EIO && uncertain == 0 && end == UINT64_MAX && sync_count == first);
        assert(appendfat_fskit_read(path, 0, data, sizeof(data), &count) == 0);
        assert(count == 1 && data[0] == 'A');
        assert(appendfat_fskit_append(path, 1, tail, 1, &end, &uncertain) == 0);
    } else if (again || mismatch) {
        /* Never report success based on a cached length alone. Inspect the
         * reopened view independently of the stopped volume. */
        assert(code == EIO && uncertain == 1 && end == UINT64_MAX);
        assert(sync_count == DIRECTORY + again);
    } else {
        /* Directory failure after rename: reconcile and fully synchronize. */
        assert(code == 0 && sync_count == 2 * DIRECTORY);
    }
    if (!again && !mismatch) {
        assert(uncertain == 0 && end == 2);
        assert(appendfat_fskit_append(path, 1, "B", 1, &end, &uncertain) == ESPIPE);
        assert(uncertain == 0 && end == 2);
    }
    assert(appendfat_fskit_read(path, 0, data, sizeof(data), &count) == 0);
    assert(count == (mismatch == OLD_END ? 1 : 1 + tail_length) && data[0] == 'A');
    if (mismatch == WRONG_TAIL)
        tail[tail_length - 1] = 'C';
    assert(memcmp(data + 1, tail, count - 1) == 0);
    printf("sync fault=%d retry fault=%d mismatch=%d barriers=%d uncertain=%d visible=%zu\n",
           first, again, mismatch, sync_count, uncertain, count);
    assert(unlink(path) == 0 && unlink(used_path) == 0 && unlink(lock_path) == 0);
}

/* Two processes present the same observed EOF. The lock must admit exactly
 * one write and the final byte must belong to the successful writer. */
static void check_writers(const char *path, uint64_t offset)
{
    uint64_t end = UINT64_MAX;
    int outcome, uncertain = -1, status;
    char result[2];
    size_t count;
    pid_t child = fork();
    assert(child >= 0);
    outcome = appendfat_fskit_append(path, offset, child == 0 ? "X" : "Y", 1,
                                     &end, &uncertain);
    assert(uncertain == 0);
    assert((outcome == 0 && end == offset + 1) ||
           (outcome == ESPIPE && end == UINT64_MAX));
    if (child == 0)
        _exit(outcome == 0 ? 0 : 1);
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status));
    assert(WEXITSTATUS(status) == (outcome == 0 ? 1 : 0));
    assert(appendfat_fskit_read(path, offset, result, sizeof(result), &count) == 0);
    assert(count == 1 && result[0] == (outcome == 0 ? 'Y' : 'X'));
}

int main(int argc, char **argv) {
    const char hello[] = "hello";
    const char world[] = " world";
    char data[64] = {0};
    uint64_t used = 0, capacity = 0, end = 0;
    size_t count = 0;
    int uncertain = -1;
    if (argc != 2) return 2;
    for (int stage = DATA; stage <= DIRECTORY; ++stage) {
        check_fault(argv[1], stage, 0, UNCHANGED);
        check_fault(argv[1], DIRECTORY, stage, UNCHANGED);
    }
    check_fault(argv[1], DIRECTORY, 0, OLD_END);
    check_fault(argv[1], DIRECTORY, 0, WRONG_TAIL);
    CHECK(appendfat_arena_create(argv[1], 64) == 0, "create scratch arena");
    CHECK(appendfat_fskit_status(argv[1], &used, &capacity) == 0 && used == 0 && capacity == 64, "initial state");
    CHECK(appendfat_fskit_append(argv[1], 0, hello, 5, &end, NULL) == EINVAL, "require publication outcome");
    CHECK(appendfat_fskit_append(argv[1], 0, hello, 5, &end, &uncertain) == 0 && end == 5, "append hello");
    CHECK(appendfat_fskit_append(argv[1], 5, world, 6, &end, &uncertain) == 0 && end == 11, "append world");
    CHECK(appendfat_fskit_append(argv[1], 0, world, 6, &end, &uncertain) == ESPIPE, "forbid overwrite/stale offset");
    CHECK(appendfat_fskit_read(argv[1], 0, data, 11, &count) == 0 && count == 11 &&
          memcmp(data, "hello world", 11) == 0, "committed prefix reopens");
    CHECK(appendfat_fskit_read(argv[1], 5, data, 6, &count) == 0 && count == 6 &&
          memcmp(data, " world", 6) == 0, "read from offset");
    CHECK(appendfat_fskit_read(argv[1], 1000, data, 6, &count) == 0 && count == 0, "EOF");
    CHECK(appendfat_fskit_append(argv[1], 11, data, 60, &end, &uncertain) == ENOSPC, "overflow");
    CHECK(appendfat_fskit_status(argv[1], &used, &capacity) == 0 && used == 11 && capacity == 64, "failed append did not commit");
    CHECK(appendfat_fskit_append(argv[1], 11, NULL, 0, &end, &uncertain) == 0 && end == 11, "empty append");
    check_writers(argv[1], end);
    puts("PASS: FSKit bridge append/reopen/overflow, publication faults and writers");
    return 0;
}
