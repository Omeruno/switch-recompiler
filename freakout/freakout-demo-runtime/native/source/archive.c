#include "game.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static uint32_t word(const uint8_t *bytes)
{
    return bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static uint32_t path_key(const char *path)
{
    uint32_t crc = UINT32_MAX;
    for (const unsigned char *p = (const unsigned char *)path; *p; ++p) {
        unsigned ch = *p;
        if (ch == '\\')
            ch = '/';
        if (ch >= 'a' && ch <= 'z')
            ch -= 'a' - 'A';
        // The original x86 routine hashes one sign-extended little-endian word per byte.
        crc ^= (uint32_t)(int32_t)(int8_t)ch;
        for (unsigned bit = 0; bit < 32; ++bit)
            crc = (crc >> 1) ^ (crc & 1 ? 0xedb88320u : 0);
    }
    return ~crc;
}

static bool script_key(const Game *game, const char *path, uint32_t *key)
{
    *key = path_key(path);
    FILE *map = open_asset(game, "filemap.txt");
    if (!map)
        return errno == ENOENT;
    char line[1024];
    bool valid = true;
    while (fgets(line, sizeof line, map)) {
        if (line[0] < '0' || line[0] > '9')
            continue;
        char *end;
        errno = 0;
        unsigned long value = strtoul(line, &end, 10);
        if (errno || value != *key || end[strspn(end, "\r\n")])
            continue;
        if (fgets(line, sizeof line, map)) {
            line[strcspn(line, "\r\n")] = '\0';
            char absolute[1024];
            valid = asset_path(game, line, absolute) && !strncasecmp(absolute + strlen(game->assets) + 1,
                                                                     "Data2/", 6);
            if (valid)
                *key = path_key(absolute + strlen(game->assets) + 1);
        } else {
            valid = false;
        }
        break;
    }
    valid = valid && !ferror(map);
    fclose(map);
    if (!valid)
        errno = EIO;
    return valid;
}

static uint8_t *read_script(FILE *archive, uint32_t key, size_t *bytes)
{
    uint8_t header[12], entry[8];
    errno = EIO;
    if (fseek(archive, 0, SEEK_END))
        return NULL;
    long length = ftell(archive);
    if (length < (long)sizeof header || fseek(archive, 0, SEEK_SET) ||
        fread(header, 1, sizeof header, archive) != sizeof header || word(header + 4) != 0x0001d0be)
        return NULL;
    uint32_t count = word(header + 8);
    long index = length - (long)count * (long)sizeof entry;
    if (!count || count > 65536 || index < (long)sizeof header || fseek(archive, index, SEEK_SET))
        return NULL;
    uint32_t offset = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (fread(entry, 1, sizeof entry, archive) != sizeof entry)
            return NULL;
        if (word(entry) == key) {
            if (offset)
                return NULL;
            offset = word(entry + 4);
            if (offset < sizeof header || offset > index - 4)
                return NULL;
        }
    }
    if (!offset) {
        errno = ENOENT;
        return NULL;
    }
    if (fseek(archive, offset, SEEK_SET) || fread(entry, 1, 4, archive) != 4)
        return NULL;
    uint32_t size = word(entry);
    if (!size || size > 1024 * 1024 || size > index - offset - 4)
        return NULL;
    uint8_t *data = malloc(size);
    if (!data || fread(data, 1, size, archive) != size) {
        free(data);
        return NULL;
    }
    *bytes = size;
    return data;
}

FILE *open_level_script(Game *g, const char *name, bool text, void **memory)
{
    char candidate[1024];
    const char *extension = strrchr(name, '.');
    if (!extension || strcasecmp(extension, ".lua") || !asset_path(g, name, candidate)) {
        errno = ENOENT;
        return NULL;
    }
    uint32_t key;
    if (!script_key(g, candidate + strlen(g->assets) + 1, &key))
        return NULL;
    FILE *archive = open_asset(g, "Data2.bnd");
    if (!archive)
        return NULL;
    size_t bytes;
    uint8_t *data = read_script(archive, key, &bytes);
    int error = errno;
    fclose(archive);
    if (!data) {
        errno = error;
        return NULL;
    }
    if (text) {
        size_t end = 0;
        for (size_t i = 0; i < bytes; ++i) {
            if (data[i] == '\r' && i + 1 < bytes && data[i + 1] == '\n')
                continue;
            data[end++] = data[i];
        }
        bytes = end;
    }
    FILE *script = fmemopen(data, bytes, "rb");
    if (!script) {
        free(data);
        return NULL;
    }
    *memory = data;
    fprintf(g->log, "Loaded Lua from Data2.bnd: %s (%zu bytes)\n", name, bytes);
    fflush(g->log);
    return script;
}
