/*
 * LD_PRELOAD shim for the sim smoke test: the camera's exFAT driver does not
 * replace a file on a rename over an existing one. It adds a second directory
 * entry of the same name, and the old one stays first, so readers keep seeing
 * the old content (the card had geotagged photos with an untagged sibling
 * still showing under the same name). One directory cannot hold two entries
 * of one name here, so the renamed copy goes aside and the old file stays
 * under the target name: what a reader by name observes on the card.
 *
 *   make smoke    (tools/smoke_test.sh sets LD_PRELOAD for g360rd-host)
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int rename(const char *from, const char *to)
{
    static int (*real)(const char *, const char *);
    char dup[4096];
    int i;
    const char *fail = getenv("EXFAT_SHIM_FAIL_RENAME");

    if (!real)
        real = dlsym(RTLD_NEXT, "rename");
    /* Optional fault injection for the smoke test: while the marker file exists,
     * the final rename of a rewritten file fails (tests the restore path). */
    if (fail && *fail && access(fail, F_OK) == 0 && strstr(from, ".g360tmp")) {
        errno = EIO;
        return -1;
    }
    if (access(to, F_OK) == 0) {
        for (i = 0; i < 1000; i++) {
            snprintf(dup, sizeof dup, "%s.dup%d", to, i);
            if (access(dup, F_OK) != 0)
                return real(from, dup);
        }
    }
    return real(from, to);
}
