// system-libraries <fallback directory> <glibc version>
//
// Graphics drivers and sound servers bring the system's own copies of basic libraries into Cafe, so Cafe
// uses those too: an older bundled copy could break them. For the ones this system lacks, prints the
// fallback directories to put in LD_LIBRARY_PATH: <fallback>/<library>/<library>, joined with colons.
// Exits with 3 where glibc is older than that version, 2.<minor>.
#include <dirent.h>
#include <dlfcn.h>
#include <gnu/libc-version.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    int major = 0, minor = 0, needed = 0;
    if (argc != 3 || sscanf(argv[2], "2.%d", &needed) != 1) return 2;
    sscanf(gnu_get_libc_version(), "%d.%d", &major, &minor);
    if (major < 2 || (major == 2 && minor < needed)) return 3;
    DIR *dir = opendir(argv[1]);
    if (!dir) return 2;
    const char *separator = "";
    for (struct dirent *entry; (entry = readdir(dir));) {
        if (entry->d_name[0] == '.' || dlopen(entry->d_name, RTLD_LAZY | RTLD_LOCAL)) continue;
        printf("%s%s/%s", separator, argv[1], entry->d_name);
        separator = ":";
    }
    return 0;
}
