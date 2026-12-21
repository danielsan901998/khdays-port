/* host/app/instance.h on Linux. Each slot is a lock file in the runtime dir (or /tmp), held open
 * for as long as this copy runs -- flock, which the system gives back when the process ends, as a
 * named mutex is on Windows. Other copies are found by looking through /proc at processes of the
 * same executable. */
#include "instance.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

static int slot;         /* 0 until a slot is taken */
static char folder[64];  /* "saves" or "saves/player<N>" */
static int lock_fd = -1; /* the slot's lock file, kept open while it is held */

/* The directory the slots' lock files live in: this user's runtime dir when there is one, /tmp
 * otherwise (both are per machine and writable without asking anything of anyone). */
static const char *lock_dir(void)
{
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (runtime != NULL && runtime[0] == '/') {
        return runtime;
    }
    return "/tmp";
}

/* Tries to take slot `number`. Returns 1 if it is ours now (the lock file stays open), or 0 if
 * another copy holds it. If the system cannot make the lock at all, the slot counts as ours, so at
 * least one copy can play. */
static int claim(int number)
{
    char name[128];
    snprintf(name, sizeof(name), "%s/khdays-player-%ld-%d.lock", lock_dir(), (long)getuid(), number);
    const int fd = open(name, O_RDWR | O_CREAT | O_CLOEXEC, 0666);
    if (fd < 0) {
        return 1; /* no place to make the lock: this copy takes the slot anyway */
    }
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        close(fd);
        return errno == EWOULDBLOCK ? 0 : 1; /* held by another: not ours; any other trouble: ours */
    }
    lock_fd = fd;
    return 1;
}

int khdays_host_player_slot(void)
{
    const char *value = getenv("KHDAYS_PLAYER_SLOT");
    if (slot != 0) {
        return slot;
    }
    /* named by the environment: the walks run as player 1 whatever else is running */
    if (value != NULL && value[0] != '\0' && atoi(value) > 0) {
        slot = atoi(value);
        return slot;
    }
    for (int number = 1;; ++number) {
        if (claim(number)) {
            slot = number;
            break;
        }
    }
    if (slot > 1) {
        fprintf(stderr, "khdays-native: another copy runs: this one is player %d (saves/player%d)\n", slot, slot);
    }
    return slot;
}

int khdays_host_player_slot_taken(void)
{
    return slot;
}

/* Creates `path` and whatever folders above it are missing. */
static void make_folder(const char *path)
{
    char copy[256];
    size_t length = strlen(path);
    if (length >= sizeof(copy)) {
        mkdir(path, 0777);
        return;
    }
    memcpy(copy, path, length + 1u);
    for (char *c = copy + 1; *c != '\0'; ++c) {
        if (*c == '/') {
            *c = '\0';
            mkdir(copy, 0777); /* there already: fine */
            *c = '/';
        }
    }
    mkdir(path, 0777);
}

const char *khdays_host_user_folder(void)
{
    if (slot == 0) {
        return "saves"; /* no slot taken (the tools and tests): use slot 1's */
    }
    if (folder[0] == '\0') {
        const int number = slot;
        if (number == 1) {
            snprintf(folder, sizeof(folder), "saves");
        } else {
            snprintf(folder, sizeof(folder), "saves/player%d", number);
            make_folder("saves");
            make_folder(folder);
        }
    }
    return folder;
}

int khdays_host_other_copies(void)
{
    /* count the processes of the same executable, other than this one (through /proc) */
    char own[4096];
    const ssize_t own_length = readlink("/proc/self/exe", own, sizeof(own) - 1u);
    DIR *procs;
    struct dirent *entry;
    int others = 0;
    if (own_length <= 0) {
        return 0;
    }
    own[own_length] = '\0';
    procs = opendir("/proc");
    if (procs == NULL) {
        return 0;
    }
    while ((entry = readdir(procs)) != NULL) {
        char path[4096], link[4096];
        ssize_t length;
        long pid;
        char *end;
        if (entry->d_name[0] < '0' || entry->d_name[0] > '9') {
            continue; /* not a process directory */
        }
        errno = 0;
        pid = strtol(entry->d_name, &end, 10);
        if (*end != '\0' || pid <= 0 || pid == (long)getpid()) {
            continue; /* unreadable, or this very copy */
        }
        snprintf(path, sizeof(path), "/proc/%s/exe", entry->d_name);
        length = readlink(path, link, sizeof(link) - 1u);
        if (length > 0) {
            link[length] = '\0';
            others += strcmp(link, own) == 0;
        }
    }
    closedir(procs);
    return others > 0;
}

/* "Player" and four digits from this machine: a hash of the computer's name
 * and of the user folder, which reveals neither. */
void khdays_host_automatic_name(char *out, size_t size)
{
    char machine[256];
    unsigned int digest = 2166136261u; /* FNV-1a */
    const char *user = khdays_host_user_folder();
    if (gethostname(machine, sizeof(machine)) == 0) {
        machine[sizeof(machine) - 1u] = '\0';
        for (size_t i = 0; machine[i] != '\0'; ++i) {
            digest = (digest ^ (unsigned char)machine[i]) * 16777619u;
        }
    }
    for (const char *c = user; *c != '\0'; ++c) {
        digest = (digest ^ (unsigned char)*c) * 16777619u;
    }
    snprintf(out, size, "Player%04u", digest % 10000u);
}

int khdays_host_player_name(const char *nickname, unsigned short *name, int room)
{
    char chosen[256];
    int length = 0;
    const int number = slot > 1 ? slot : 0;
    const char *named = getenv("KHDAYS_NAME");
    if (named == NULL || named[0] == '\0') { /* none: the settings' name or an automatic one */
        if (nickname != NULL && nickname[0] != '\0') {
            snprintf(chosen, sizeof(chosen), "%s", nickname);
        } else {
            khdays_host_automatic_name(chosen, sizeof(chosen));
        }
    } else {
        snprintf(chosen, sizeof(chosen), "%s", named);
    }
    for (const char *c = chosen; *c != '\0' && length < room; ++c) {
        if (*c >= 0x20 && *c < 0x7f) {
            name[length++] = (unsigned short)*c;
        }
    }
    if (number > 0 && room > 0) {
        /* player N's copy on this PC: the number goes last, replacing the
         * name's last letter if the name is full */
        if (length >= room) {
            length = room - 1;
        }
        name[length++] = (unsigned short)('0' + number % 10);
    }
    return length;
}