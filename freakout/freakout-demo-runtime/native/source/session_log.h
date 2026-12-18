#ifndef FO_SESSION_LOG_H
#define FO_SESSION_LOG_H
#include <errno.h>
#include <stdio.h>
#include <sys/stat.h>

// Never truncate a prior run. Archive only between launches and only to a
// vacant name. If rotation fails, append to the current file instead.
static inline FILE *session_log_open(const char *path, long limit)
{
    struct stat st;
    if (stat(path, &st) == 0 && st.st_size >= limit) {
        char archive[256];
        for (unsigned i = 1; i <= 999; ++i) {
            int n = snprintf(archive, sizeof archive, "%s.%03u", path, i);
            if (n < 0 || (size_t)n >= sizeof archive)
                break;
            if (stat(archive, &st) == 0)
                continue;
            if (errno == ENOENT && rename(path, archive) == 0) {
                FILE *fresh = fopen(path, "a");
                if (fresh)
                    return fresh;
                // Keep the archived data accessible even if creation failed.
                if (stat(path, &st) != 0 && errno == ENOENT)
                    rename(archive, path);
            }
            break;
        }
    }
    return fopen(path, "a");
}
#endif
