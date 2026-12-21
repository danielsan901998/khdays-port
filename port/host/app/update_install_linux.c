/* host/app/update_install.h on Linux: this port's updater installs over a Windows installation with
 * an Inno Setup installer, which has no counterpart here -- so there is nothing to install with. The
 * download folder still exists (the update check's own files go in it), and the clean-up still runs;
 * running one says why not. */
#include "update_install.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define FOLDER "khdays-update"
#define INSTALLER_PREFIX "KH358-2-Days-Port-Setup-"

/* The temporary files' folder, with the update's own inside it: 1, or 0. */
static int make_folder(char *out, size_t size)
{
    const char *temp = getenv("TMPDIR");
    if (temp == NULL || temp[0] == '\0') {
        temp = "/tmp";
    }
    if ((size_t)snprintf(out, size, "%s/%s", temp, FOLDER) >= size) {
        return 0;
    }
    mkdir(out, 0777); /* there already: fine */
    return access(out, W_OK | X_OK) == 0;
}

int khdays_update_install_possible(void)
{
    return 0; /* no installer to run over this copy on Linux */
}

int khdays_update_install_folder(char *out, size_t size)
{
    char folder[4096];
    if (!make_folder(folder, sizeof(folder))) {
        return 0;
    }
    const int n = snprintf(out, size, "%s/", folder); /* the closing slash Windows's version ends with */
    return n > 0 && (size_t)n < size;
}

void khdays_update_install_clean(void)
{
    char folder[4096];
    DIR *dir;
    struct dirent *entry;
    if (!make_folder(folder, sizeof(folder))) {
        return;
    }
    dir = opendir(folder);
    if (dir == NULL) {
        return;
    }
    while ((entry = readdir(dir)) != NULL) {
        char path[4096];
        size_t length = strlen(entry->d_name);
        if (length >= sizeof(INSTALLER_PREFIX) - 1u && memcmp(entry->d_name, INSTALLER_PREFIX, sizeof(INSTALLER_PREFIX) - 1u) == 0) {
            snprintf(path, sizeof(path), "%s/%s", folder, entry->d_name);
            unlink(path); /* the installer still running is kept by the system */
        }
    }
    closedir(dir);
}

int khdays_update_install_run(const char *file, char *why, size_t size)
{
    (void)file;
    snprintf(why, size, "there is no installer to run on Linux");
    return 0;
}