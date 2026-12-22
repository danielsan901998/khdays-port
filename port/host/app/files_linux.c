/* files.h on Linux: the same write-a-temporary-then-rename atomicity, with fsync where Windows
 * has FlushFileBuffers and MoveFileExW's WRITE_THROUGH. */
#include "files.h"

#include <SDL3/SDL.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

/* Creates the folders above `path` that are missing (only "/" separates them here). */
static void make_folders(const char *path)
{
    char *copy = strdup(path);
    if (copy == NULL) {
        return;
    }
    for (char *c = copy + 1; *c != '\0'; ++c) {
        if (*c == '/') {
            const char keep = *c;
            *c = '\0';
            mkdir(copy, 0777); /* there already: fine */
            *c = keep;
        }
    }
    free(copy);
}

/* Fsyncs `path`'s folder, so a rename over it survives a power cut (MoveFileExW's WRITE_THROUGH). */
static void fsync_folder(const char *path)
{
    const char *slash = strrchr(path, '/');
    const size_t length = slash != NULL ? (size_t)(slash - path) : 0u;
    char *folder = length > 0u ? (char *)malloc(length + 1u) : NULL;
    int fd;
    if (folder == NULL) {
        return; /* no folder to name, or no memory: the file itself is already on disk */
    }
    memcpy(folder, path, length);
    folder[length] = '\0';
    fd = open(folder, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        fsync(fd);
        close(fd);
    }
    free(folder);
}

int khdays_host_write_file_atomic(const char *path, const void *data, size_t size)
{
    /* the temporary file is beside it, named after this process, so two copies never share one */
    char *temp = (char *)malloc(strlen(path) + 32u);
    const unsigned char *at = (const unsigned char *)data;
    size_t left = size;
    int fd;
    int ok = 0;
    if (temp == NULL) {
        fprintf(stderr, "host: the file name %s cannot be used\n", path);
        return 0;
    }
    snprintf(temp, strlen(path) + 32u, "%s.%ld.tmp", path, (long)getpid());
    make_folders(path);
    fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        fprintf(stderr, "host: cannot write beside %s (%s)\n", path, strerror(errno));
        free(temp);
        return 0;
    }
    while (left > 0) {
        const ssize_t done = write(fd, at, left);
        if (done <= 0) {
            break;
        }
        at += (size_t)done;
        left -= (size_t)done;
    }
    ok = left == 0 && fsync(fd) == 0;
    close(fd);
    /* Windows refuses to replace a read-only target (MoveFileExW fails with access denied, and the
     * saves' commit is told its save failed); rename(2) here does not look at the destination's
     * mode bits, so check them: an existing file nobody may write stands in for READONLY. */
    if (ok) {
        struct stat info;
        if (stat(path, &info) == 0 && (info.st_mode & 0222) == 0) {
            ok = 0;
        }
    }
    if (ok && rename(temp, path) != 0) {
        ok = 0;
    }
    if (!ok) {
        fprintf(stderr, "host: cannot write %s (%s); it stays as it was\n", path, strerror(errno));
        unlink(temp);
    } else {
        fsync_folder(path);
    }
    free(temp);
    return ok;
}

long khdays_host_read_file(const char *path, void *data, size_t room)
{
    unsigned char *at = (unsigned char *)data;
    long total = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    while ((size_t)total < room) {
        const ssize_t done = read(fd, at + total, room - (size_t)total);
        if (done <= 0) {
            break;
        }
        total += (long)done;
    }
    close(fd);
    return total;
}

void khdays_host_local_time(int *hour, int *minute, int *second)
{
    SDL_Time now = 0;
    SDL_DateTime t;
    SDL_zero(t);
    if (SDL_GetCurrentTime(&now) && SDL_TimeToDateTime(now, &t, false)) {
        *hour = t.hour;
        *minute = t.minute;
        *second = t.second;
    } else {
        *hour = *minute = *second = 0;
    }
}