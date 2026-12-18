// Run in a temporary directory. No application or game data is loaded.
#include <assert.h>
#include <string.h>
#include "../native/source/session_log.h"

static void record(const char *text, long limit)
{
    FILE *f = session_log_open("sample.log", limit);
    assert(f && fputs(text, f) >= 0);
    assert(fclose(f) == 0);
}

static void check(const char *path, const char *expected)
{
    char bytes[128] = {0};
    FILE *f = fopen(path, "rb");
    assert(f && fread(bytes, 1, sizeof bytes, f) == strlen(expected));
    assert(!strcmp(bytes, expected));
    fclose(f);
}

int main(void)
{
    record("first run\n", 1024);
    record("allocation failed\n", 1024);
    check("sample.log", "first run\nallocation failed\n");
    record("second run\n", 10);
    record("third run\n", 10);
    check("sample.log.001", "first run\nallocation failed\n");
    check("sample.log.002", "second run\n");
    check("sample.log", "third run\n");
}
