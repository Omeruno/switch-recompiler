#include "game.h"
#include <ctype.h>
#include <errno.h>
#include <unistd.h>
#include <math.h>
#include <sys/stat.h>
#include <time.h>
#include "exports.inc"
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static const char *str(uint32_t address)
{
    return (const char *)guest_pointer(address);
}

static const char save_backup_suffix[] = ".freakout-previous";

static bool fopen_failure(Game *game, int error)
{
    uint32_t data = thread_crt(game);
    if (data)
        wr32(data + 8, error);
    return result(game, 0, 0);
}

static void log_lua_error(Game *game, uint32_t buffer)
{
    if (!FO_STEAM_EDITION || rd32(game->cpu.esp) != 0x006661c1)
        return;
    uint32_t state = arg(game, 3);
    if (!state || !game_bytes(game, state, 0x5c) || rd32(state + 0x58) != buffer - 4)
        return;
    uint32_t top = rd32(state + 8);
    unsigned status = arg(game, 4);
    fprintf(game->log, "Lua protected error %u at Present #%u", status, game->presents);
    if (top >= 16 && game_bytes(game, top - 16, 16) && rd32(top - 16) == 4) {
        uint32_t string = rd32(top - 8);
        if (string && game_bytes(game, string, 16)) {
            unsigned bytes = rd32(string + 12);
            if (bytes > 240)
                bytes = 240;
            const char *text = (const char *)game_bytes(game, string + 16, bytes);
            if (text)
                fprintf(game->log, ": %.*s", (int)bytes, text);
        }
    }
    fputc('\n', game->log);
    fflush(game->log);
}

static bool guest_longjmp(Game *game, uint32_t buffer, uint32_t value)
{
    if (!buffer || !game_bytes(game, buffer, 40))
        return false;
    log_lua_error(game, buffer);
    const uint32_t stack = rd32(buffer + 16), target = rd32(buffer + 20);
    // MSVCR71 _setjmp3 records a VC20 marker and an optional SEH unwind callback.
    // Restore directly when no Windows exception frames have to be unwound.
    if (rd32(buffer + 24) != rd32(0) || rd32(buffer + 32) != 0x56433230 || rd32(buffer + 36) ||
        stack < game->cpu.esp || !game_bytes(game, stack, 4) || !has_block(target)) {
        fprintf(game->log, "Cannot restore MSVCR71 jump buffer %08x (target %08x)\n", buffer, target);
        return false;
    }
    game->cpu.ebp = rd32(buffer);
    game->cpu.ebx = rd32(buffer + 4);
    game->cpu.edi = rd32(buffer + 8);
    game->cpu.esi = rd32(buffer + 12);
    game->cpu.esp = stack + 4;
    game->cpu.eip = target;
    game->cpu.eax = value ? value : 1;
    return true;
}

static int replace_save(const char *pending, const char *path)
{
    if (!rename(pending, path))
        return 0;
    if (errno != EEXIST)
        return -1;

    // The Switch SD filesystem can refuse to rename over an existing entry.
    // Keep the readable save until the flushed replacement is installed.
    struct stat status;
    if (stat(path, &status))
        return -1;
    if (!S_ISREG(status.st_mode)) {
        errno = EISDIR;
        return -1;
    }
    char backup[1056];
    snprintf(backup, sizeof backup, "%s%s", path, save_backup_suffix);
    if ((unlink(backup) && errno != ENOENT) || rename(path, backup))
        return -1;
    if (rename(pending, path)) {
        int error = errno;
        if (!rename(backup, path))
            errno = error;
        return -1;
    }
    unlink(backup);
    return 0;
}

static FILE *settings_720p(FILE *original, void **memory)
{
    char source[4096];
    size_t bytes = fread(source, 1, sizeof source - 1, original);
    bool complete = feof(original) && !ferror(original);
    rewind(original);
    if (!complete)
        return original;
    source[bytes] = 0;
    char *settings = malloc(bytes + sizeof "width 1280\nheight 720\n");
    if (!settings)
        return original;

    char *next = settings;
    for (const char *line = source, *end; *line; line = end) {
        end = strchr(line, '\n');
        end = end ? end + 1 : line + strlen(line);
        const char *replacement = NULL;
        const char *key = line + strspn(line, " \t");
        size_t key_length = strcspn(key, " \t\r\n");
        if (key_length == 5 && !memcmp(key, "width", 5))
            replacement = "width 1280\n";
        else if (key_length == 6 && !memcmp(key, "height", 6))
            replacement = "height 720\n";
        size_t length = replacement ? strlen(replacement) : (size_t)(end - line);
        if ((size_t)(next - settings) + length > bytes + sizeof "width 1280\nheight 720\n") {
            free(settings);
            return original;
        }
        memcpy(next, replacement ? replacement : line, length);
        next += length;
    }
    FILE *override = next == settings ? NULL : fmemopen(settings, next - settings, "rb");
    if (!override) {
        free(settings);
        return original;
    }
    fclose(original);
    *memory = settings;
    return override;
}

static bool open_file(Game *g, uint32_t name, uint32_t mode)
{
    const char *filename = str(name), *method = str(mode);
    bool writing = !strcmp(method, "wb") || !strcmp(method, "w");
    if (!writing && strcmp(method, "rb") && strcmp(method, "r"))
        return result(g, 0, 0);
    bool profile = !strcasecmp(filename, "Data\\User\\profile.pro") ||
                   !strcasecmp(filename, "Data/User/profile.pro");
    const char *eligible = profile ? "Data/User/profile.pro" :
        !strcasecmp(filename, "language.cfg") ? "language.cfg" : NULL;
    char path[1024], temp[1056];
    FILE *file = NULL;
    void *memory = NULL;
    if (writing) {
        if (!eligible || !asset_path(g, eligible, path))
            return result(g, 0, 0);
        snprintf(temp, sizeof temp, "%s.tmp.XXXXXX", path);
        int descriptor = mkstemp(temp);
        if (descriptor < 0)
            return result(g, 0, 0);
        file = fdopen(descriptor, "wb");
        if (!file) {
            close(descriptor);
            unlink(temp);
        }
    } else {
        errno = ENOENT;
        file = open_asset(g, filename);
        int error = errno;
        if (file && g->prefer_720p && !strcasecmp(filename, "config.cfg"))
            file = settings_720p(file, &memory);
        bool recovered = false;
        if (!file && errno == ENOENT && eligible) {
            char backup[64];
            snprintf(backup, sizeof backup, "%s%s", eligible, save_backup_suffix);
            file = open_asset(g, backup);
            recovered = file != NULL;
            error = errno;
        }
        if (FO_STEAM_EDITION && profile) {
            fprintf(g->log, "Profile read at Present #%u: %s\n",
                    g->presents, recovered ? "recovered previous save" : file ? "opened" : "not found");
            fflush(g->log);
        }
        if (!file && error == ENOENT) {
            file = open_level_script(g, filename, !strcmp(method, "r"), &memory);
            error = errno;
        }
        if (!file) {
            size_t length = strlen(filename);
            if (length >= 4 && !strcasecmp(filename + length - 4, ".lua")) {
                fprintf(g->log, "Lua fopen failed: %s (%s)\n", filename, strerror(error));
                fflush(g->log);
            }
            return fopen_failure(g, error);
        }
    }
    if (!file)
        return result(g, 0, 0);
    for (unsigned i = 0; i < MAX_FILES; ++i) {
        if (!g->files[i]) {
            if (writing) {
                char *pending = strdup(temp), *final = strdup(path);
                if (!pending || !final) {
                    free(pending);
                    free(final);
                    break;
                }
                g->pending_save[i] = pending;
                g->save_path[i] = final;
            }
            uint32_t handle = BSS + 0x1000 + CRT_FILE_SIZE * i;
            memset(guest_pointer(handle), 0, CRT_FILE_SIZE);
            wr32(handle + 12, writing ? 2 : 1);
            g->files[i] = file;
            g->file_memory[i] = memory;
            g->archive_file[i] = !strcasecmp(str(name), "Data2.bnd");
            if (g->archive_file[i])
                fprintf(g->log, "Opened game archive Data2.bnd\n");
            return result(g, handle, 0);
        }
    }
    fclose(file);
    free(memory);
    if (writing)
        unlink(temp);
    return result(g, 0, 0);
}

static unsigned file_index(const Game *g, uint32_t handle)
{
    uint32_t offset = handle - (BSS + 0x1000);
    unsigned index = offset / CRT_FILE_SIZE;
    return offset % CRT_FILE_SIZE || index >= MAX_FILES || !g->files[index] ? MAX_FILES : index;
}

static bool file_call(Game *g, const char *name, uint32_t arguments, uint32_t handle)
{
    unsigned slot = file_index(g, handle);
    if (handle == CRT_IOB + CRT_FILE_SIZE || handle == CRT_IOB + 2 * CRT_FILE_SIZE) {
        if (!strcmp(name, "fputc"))
            return result(g, fputc((int)arguments, g->log), 0);
        if (!strcmp(name, "fputs"))
            return result(g, fputs(str(arguments), g->log), 0);
        if (!strcmp(name, "fflush"))
            return result(g, fflush(g->log), 0);
    }
    if (slot == MAX_FILES)
        return false;
    FILE *file = g->files[slot];
    const char *pending = g->pending_save[slot];
    if (!strcmp(name, "fclose")) {
        g->files[slot] = NULL;
        const char *failure = ferror(file) ? "write" : NULL;
        int error = failure ? EIO : 0;
        if (pending && !failure && (fflush(file) || fsync(fileno(file)))) {
            failure = "flush";
            error = errno;
        }
        if (fclose(file) && !failure) {
            failure = "close";
            error = errno;
        }
        free(g->file_memory[slot]);
        g->file_memory[slot] = NULL;
        if (pending) {
            if (!failure && replace_save(pending, g->save_path[slot])) {
                failure = "replace";
                error = errno;
            }
            if (failure) {
                unlink(pending);
                fprintf(g->log, "Could not save %s (%s, errno=%d)\n", g->save_path[slot], failure, error);
            } else {
                fprintf(g->log, "Saved %s\n", g->save_path[slot]);
            }
            free(g->pending_save[slot]);
            free(g->save_path[slot]);
            g->pending_save[slot] = g->save_path[slot] = NULL;
        }
        return result(g, failure ? UINT32_MAX : 0, 0);
    }
    if (!strcmp(name, "ftell"))
        return result(g, ftell(file), 0);
    if (!strcmp(name, "fgets")) {
        int size = (int32_t)arg(g, 1);
        char *data = size > 0 ? (char *)game_bytes(g, arguments, size) : NULL;
        if (!data)
            return result(g, 0, 0);
        bool read = fgets(data, size, file) != NULL;
        if (read)
            g->file_bytes += strlen(data);
        uint32_t flags = (feof(file) ? 0x10 : 0) | (ferror(file) ? 0x20 : 0);
        wr32(handle + 12, rd32(handle + 12) | flags);
        return result(g, read ? arguments : 0, 0);
    }
    if (!strcmp(name, "fflush"))
        return result(g, fflush(file), 0);
    if (!strcmp(name, "fputc") || !strcmp(name, "fputs")) {
        if (!pending)
            return result(g, UINT32_MAX, 0);
        int value = !strcmp(name, "fputc") ? fputc((int)arguments, file) : fputs(str(arguments), file);
        if (value == EOF && ferror(file))
            wr32(handle + 12, rd32(handle + 12) | 0x20);
        return result(g, value, 0);
    }
    if (!strcmp(name, "getc") || !strcmp(name, "fgetc")) {
        int value = fgetc(file);
        if (value == EOF) {
            uint32_t flags = (feof(file) ? 0x10 : 0) | (ferror(file) ? 0x20 : 0);
            wr32(handle + 12, rd32(handle + 12) | flags);
        } else {
            ++g->file_bytes;
        }
        return result(g, value == EOF ? UINT32_MAX : (uint32_t)value, 0);
    }
    if (!strcmp(name, "ungetc")) {
        int value = ungetc((int32_t)arguments, file);
        if (value != EOF)
            wr32(handle + 12, rd32(handle + 12) & ~0x10u);
        return result(g, value == EOF ? UINT32_MAX : (uint32_t)value, 0);
    }
    if (!strcmp(name, "fseek")) {
        int value = fseek(file, (int32_t)arg(g, 1), arg(g, 2));
        if (!value)
            wr32(handle + 12, rd32(handle + 12) & ~0x10);
        return result(g, value, 0);
    }
    uint32_t size = arg(g, 1), count = arg(g, 2);
    if (!size || !count)
        return result(g, 0, 0);
    uint64_t requested = (uint64_t)size * count;
    void *output = requested <= LOW_SIZE ? game_bytes(g, arguments, requested) : NULL;
    if (!output)
        return false;
    if (!strcmp(name, "fwrite")) {
        if (!pending)
            return result(g, 0, 0);
        size_t written = fwrite(output, size, count, file);
        if (written != count)
            wr32(handle + 12, rd32(handle + 12) | 0x20);
        return result(g, written, 0);
    }
    bool archive = g->archive_file[slot];
    bool detail = archive;
#ifdef __SWITCH__
    detail = archive && g->presents < 8;
#endif
    long offset = detail ? ftell(file) : -1;
    size_t read = fread(output, 1, requested, file);
    if (archive && read)
        ++g->archive_reads;
    if (offset >= 0 && read) {
        fprintf(g->log, "Archive read #%u offset=%ld size=%zu sha256=", g->archive_reads, offset, read);
        log_hash(g->log, output, read);
        fputc('\n', g->log);
    }
    g->file_bytes += read;
    if (feof(file))
        wr32(handle + 12, rd32(handle + 12) | 0x10);
    if (ferror(file))
        wr32(handle + 12, rd32(handle + 12) | 0x20);
    return result(g, read / size, 0);
}

static bool format(Game *g, uint32_t output, uint32_t pattern, uint32_t arguments,
                   FILE *stream, uint32_t guest_stream)
{
    char data[4096];
    size_t offset = 0;
    for (const char *p = str(pattern); *p;) {
        if (*p != '%') {
            if (offset >= sizeof data - 1)
                return false;
            data[offset++] = *p++;
            continue;
        }
        char spec[32];
        const char *start = p++;
        p += strspn(p, "-+ #0.123456789");
        size_t length = p - start;
        if (*p == 'l' && p[1] && strchr("diouxX", p[1]))
            ++p; // MSVCR71 long is 32 bits.
        if (!*p || length + 2 > sizeof spec)
            return false;
        const char conversion = *p++;
        memcpy(spec, start, length);
        spec[length++] = conversion;
        spec[length] = 0;
        int written;
        char *dest = data + offset;
        size_t available = sizeof data - offset;
        if (conversion == '%') {
            written = snprintf(dest, available, "%%");
        } else if (conversion == 's') {
            uint32_t pointer = rd32(arguments);
            written = snprintf(dest, available, spec, pointer ? str(pointer) : "(null)");
        } else if (strchr("di", conversion)) {
            written = snprintf(dest, available, spec, (int32_t)rd32(arguments));
        } else if (strchr("xXuo", conversion)) {
            written = snprintf(dest, available, spec, rd32(arguments));
        } else if (conversion == 'c') {
            written = snprintf(dest, available, spec, (int)rd32(arguments));
        } else if (strchr("fFeEgG", conversion)) {
            written = snprintf(dest, available, spec, rdf64(arguments));
            arguments += 4;
        } else {
            fprintf(g->log, "Unsupported CRT format: %s\n", str(pattern));
            return false;
        }
        if (conversion != '%')
            arguments += 4;
        if (written < 0 || (size_t)written >= available)
            return false;
        offset += written;
    }
    data[offset] = 0;
    if (stream) {
        bool unbuffered = guest_stream == CRT_IOB + 2 * CRT_FILE_SIZE;
        if (fwrite(data, 1, offset, stream) != offset || (unbuffered && fflush(stream))) {
            if (guest_stream)
                wr32(guest_stream + 12, rd32(guest_stream + 12) | 0x20);
            return result(g, UINT32_MAX, 0);
        }
        return result(g, offset, 0);
    }
    void *destination = game_bytes(g, output, offset + 1);
    if (!destination)
        return false;
    memcpy(destination, data, offset + 1);
    return result(g, offset, 0);
}

static bool scan(Game *g, const char *input, const char *pattern)
{
    unsigned assigned = 0;
    while (*pattern) {
        if (isspace((unsigned char)*pattern)) {
            while (isspace((unsigned char)*input))
                ++input;
            ++pattern;
            continue;
        }
        if (*pattern != '%' || pattern[1] == '%') {
            if (*pattern == '%')
                ++pattern;
            if (!*input)
                return result(g, assigned ? assigned : UINT32_MAX, 0);
            if (*input++ != *pattern++)
                break;
            continue;
        }
        ++pattern;
        unsigned width = 0;
        while (*pattern >= '0' && *pattern <= '9') {
            width = width * 10 + (unsigned)(*pattern++ - '0');
            if (width > 65536)
                return false;
        }
        bool wide = *pattern == 'l';
        if (wide)
            ++pattern;
        char conversion = *pattern++;
        if (!conversion || !strchr("csfdiux", conversion) || (wide && conversion != 'f'))
            return false;
        if (conversion != 'c')
            while (isspace((unsigned char)*input))
                ++input;
        if (!*input)
            return result(g, assigned ? assigned : UINT32_MAX, 0);

        uint32_t destination = arg(g, 2 + assigned);
        if (conversion == 's' || conversion == 'c') {
            size_t count = 0;
            size_t limit = width ? width : conversion == 'c' ? 1 : 65536;
            while (count < limit && input[count] && (conversion == 'c' || !isspace((unsigned char)input[count])))
                ++count;
            if (conversion == 'c' && count != limit)
                return result(g, assigned ? assigned : UINT32_MAX, 0);
            char *output = destination ? (char *)game_bytes(g, destination, count + (conversion == 's')) : NULL;
            if (!output)
                return false;
            memcpy(output, input, count);
            if (conversion == 's')
                output[count] = 0;
            input += count;
        } else {
            char spec[16];
            if (width)
                snprintf(spec, sizeof spec, "%%%u%s%c%%n", width, wide ? "l" : "", conversion);
            else
                snprintf(spec, sizeof spec, "%%%s%c%%n", wide ? "l" : "", conversion);
            union { unsigned u; int i; float f; double d; } value;
            int consumed = 0, matches;
            if (wide) matches = sscanf(input, spec, &value.d, &consumed);
            else if (conversion == 'f') matches = sscanf(input, spec, &value.f, &consumed);
            else if (conversion == 'd' || conversion == 'i') matches = sscanf(input, spec, &value.i, &consumed);
            else matches = sscanf(input, spec, &value.u, &consumed);
            if (matches != 1 || consumed <= 0)
                break;
            size_t bytes = wide ? 8 : 4;
            void *output = destination ? game_bytes(g, destination, bytes) : NULL;
            if (!output)
                return false;
            memcpy(output, &value, bytes);
            input += consumed;
        }
        ++assigned;
    }
    return result(g, assigned, 0);
}

bool crt_dispatch(Game *g, const Import *call)
{
    if (strcmp(call->dll, "MSVCR71.dll") && strcmp(call->dll, "msvcr71.dll"))
        return false;
    const char *name = call->name;
    #define IS(s) (!strcmp(name, (s)))
    uint32_t a = arg(g, 0);
    if (IS("memchr")) {
        uint32_t n = arg(g, 2);
        const unsigned char *source = game_bytes(g, a, n);
        if (!source)
            return false;
        const unsigned char *found = memchr(source, arg(g, 1), n);
        return result(g, found ? a + (found - source) : 0, 0);
    }
    if (IS("__p__fmode") || IS("__p__commode"))
        return result(g, BSS + (IS("__p__fmode") ? 8 : 12), 0);
    if (IS("__set_app_type")) {
        wr32(BSS + 0x20, a);
        return result(g, 0, 0);
    }
    if (IS("_controlfp")) {
#ifdef FO_X87_RC
        uint32_t flags = (g->cpu.fo_control & ~arg(g, 1)) | (a & arg(g, 1));
#ifdef FO_STEAM_GPU_TEST
        static unsigned changes;
        if (flags != g->cpu.fo_control && changes++ < 32)
            fprintf(g->log, "FPControl #%u thread=%u caller=%08x old=%08x new=%08x mask=%08x\n",
                    g->presents + 1, g->current_thread, rd32(g->cpu.esp), g->cpu.fo_control, flags, arg(g, 1));
#endif
        g->cpu.fo_control = flags;
#else
        uint32_t flags = (rd32(BSS + 0x24) & ~arg(g, 1)) | (a & arg(g, 1));
        wr32(BSS + 0x24, flags);
#endif
        return result(g, flags, 0);
    }
    if (IS("_onexit"))
        return result(g, a, 0);
    if (IS("__getmainargs")) {
        wr32(a, 1);
        wr32(arg(g, 1), ARGV);
        wr32(arg(g, 2), ARGV + 4);
        return result(g, 0, 0);
    }
    if (IS("___setlc_active_func"))
        return result(g, rd32(BSS + 0x210), 0);
    if (IS("___unguarded_readlc_active_add_func"))
        return result(g, BSS + 0x214, 0);
    if (IS("___lc_handle_func"))
        return result(g, BSS + 0x220, 0);
    if (IS("__pctype_func"))
        return result(g, BSS + 0x402, 0);
    if (IS("___lc_codepage_func") || IS("_ismbblead"))
        return result(g, 0, 0); // C locale uses single byte characters.
    if (IS("setlocale")) {
        if (arg(g, 1)) {
            const char *locale = str(arg(g, 1));
            if (*locale && strcmp(locale, "C"))
                return result(g, 0, 0);
        }
        memcpy(guest_pointer(BSS + 0x200), "C", 2);
        return result(g, BSS + 0x200, 0);
    }
    if (IS("malloc") || IS("??2@YAPAXI@Z")) {
        uint32_t pointer = allocate(g, a);
        if (!pointer)
            fprintf(g->log, "Guest allocation failed: %u bytes, guest heap %u/%u, resource heap %u/%u\n",
                    a, g->heap.top - HEAP_START, g->heap.limit - HEAP_START,
                    g->resources.top - RESOURCE_HEAP_START, g->resources.limit - RESOURCE_HEAP_START);
        return result(g, pointer, 0);
    }
    if (IS("free") || IS("??3@YAXPAX@Z") || IS("??_V@YAXPAX@Z"))
        return guest_release(g, a) && result(g, 0, 0);
    if (IS("realloc")) {
        uint32_t size = arg(g, 1), pointer = reallocate(g, a, size);
        if (!pointer && size)
            fprintf(g->log, "Guest realloc failed: %08x to %u bytes (%zu live spans)\n",
                    a, size, g->heap.span_count);
        return result(g, pointer, 0);
    }
    if (IS("fopen"))
        return open_file(g, a, arg(g, 1));
    if (IS("sscanf"))
        return scan(g, str(a), str(arg(g, 1)));
    if (IS("fread") || IS("fwrite") || IS("fseek") || IS("ftell") || IS("fclose"))
        return file_call(g, name, a, IS("fread") || IS("fwrite") ? arg(g, 3) : a);
    if (IS("fgets") || IS("fputc") || IS("fputs"))
        return file_call(g, name, a, arg(g, IS("fgets") ? 2 : 1));
    if (IS("fflush")) {
        if (a)
            return file_call(g, name, a, a);
        int status = fflush(g->log);
        for (unsigned i = 0; i < MAX_FILES; ++i)
            if (g->pending_save[i] && fflush(g->files[i]))
                status = EOF;
        return result(g, status, 0);
    }
    if (IS("getc") || IS("fgetc") || IS("ungetc"))
        return file_call(g, name, a, IS("ungetc") ? arg(g, 1) : a);
    if (IS("time")) {
        time_t now = time(NULL);
        uint32_t value = now < 0 || now > INT32_MAX ? UINT32_MAX : (uint32_t)now;
        if (a) {
            if (!game_bytes(g, a, 4))
                return false;
            wr32(a, value);
        }
        return result(g, value, 0);
    }
    if (IS("srand")) {
        g->random = a;
        return result(g, 0, 0);
    }
    if (IS("rand")) {
        g->random = g->random * 214013 + 2531011;
        return result(g, (g->random >> 16) & 0x7fff, 0);
    }
    if (IS("toupper") || IS("tolower"))
        return result(g, a > 255 ? a : (uint32_t)(IS("toupper") ? toupper(a) : tolower(a)), 0);
    if (IS("towupper")) {
        uint16_t wide = a;
        if (wide >= 'a' && wide <= 'z')
            wide -= 'a' - 'A';
        return result(g, wide, 0);
    }
    if (IS("isalnum") || IS("isalpha") || IS("iscntrl") || IS("isdigit") || IS("isprint") || IS("isspace")) {
        if (a > 255)
            return result(g, 0, 0);
        bool matched;
        if (IS("isalnum")) matched = isalnum(a);
        else if (IS("isalpha")) matched = isalpha(a);
        else if (IS("iscntrl")) matched = iscntrl(a);
        else if (IS("isdigit")) matched = isdigit(a);
        else if (IS("isprint")) matched = isprint(a);
        else matched = isspace(a);
        return result(g, matched, 0);
    }
    if (IS("strlen"))
        return result(g, strlen(str(a)), 0);
    if (IS("atoi"))
        return result(g, atoi(str(a)), 0);
    if (IS("strchr") || IS("strrchr") || IS("strstr") || IS("strpbrk")) {
        const char *text = str(a);
        uint32_t second = arg(g, 1);
        const char *position;
        if (IS("strchr")) position = strchr(text, second);
        else if (IS("strrchr")) position = strrchr(text, second);
        else if (IS("strpbrk")) position = strpbrk(text, str(second));
        else position = strstr(text, str(second));
        return result(g, position ? a + (position - text) : 0, 0);
    }
    if (IS("strcspn"))
        return result(g, strcspn(str(a), str(arg(g, 1))), 0);
    if (IS("qsort") && has_block(guest_qsort)) {
        g->cpu.eip = guest_qsort;
        return true;
    }
    if (IS("_setjmp3") && has_block(guest_setjmp3)) {
        g->cpu.eip = guest_setjmp3;
        return true;
    }
    if (IS("longjmp"))
        return guest_longjmp(g, a, arg(g, 1));
    if (IS("_mkdir")) {
        char path[1024];
        if (strcasecmp(str(a), "Data\\User") && strcasecmp(str(a), "Data/User"))
            return false;
        return result(g, asset_path(g, str(a), path) ? (uint32_t)mkdir(path, 0777) : UINT32_MAX, 0);
    }
    if (IS("_errno") || IS("__doserrno")) {
        uint32_t data = thread_crt(g);
        return data && result(g, data + (IS("_errno") ? 8 : 12), 0);
    }
    if (IS("strerror")) {
        GuestThread *thread = &g->threads[g->current_thread];
        enum { ERROR_MESSAGE_BYTES = 128 };
        if (!thread->error_message)
            thread->error_message = allocate(g, ERROR_MESSAGE_BYTES);
        if (!thread->error_message)
            return result(g, 0, 0);
        snprintf((char *)guest_pointer(thread->error_message), ERROR_MESSAGE_BYTES, "%s", strerror((int32_t)a));
        return result(g, thread->error_message, 0);
    }
    if (IS("__uncaught_exception")) {
        uint32_t data = thread_crt(g);
        return data && result(g, rd32(data + 0x84) != 0, 0);
    }
    if (IS("localeconv")) {
        uint32_t table = BSS + 0x800, decimal = table + 64;
        memset(guest_pointer(table), 127, 48);
        memcpy(guest_pointer(decimal), ".", 2);
        wr32(table, decimal);
        for (unsigned i = 1; i < 10; ++i)
            wr32(table + i * 4, decimal + 1);
        return result(g, table, 0);
    }
    if (IS("atof") || IS("strtod")) {
        char *end;
        errno = 0;
        fpush(&g->cpu, strtod(str(a), &end));
        if (IS("strtod") && arg(g, 1))
            wr32(arg(g, 1), a + (end - str(a)));
        if (errno == ERANGE) {
            uint32_t data = thread_crt(g);
            if (data)
                wr32(data + 8, 34);
        }
        return result(g, 0, 0);
    }
    if (IS("strtol") || IS("strtoul")) {
        char *end = (char *)str(a);
        uint32_t base = arg(g, 2);
        if (base == 1 || base > 36)
            return result(g, 0, 0);
        errno = 0;
        long long value = strtoll(str(a), &end, base);
        int64_t lower = IS("strtoul") ? -(int64_t)UINT32_MAX : INT32_MIN;
        int64_t upper = IS("strtoul") ? UINT32_MAX : INT32_MAX;
        if (value < lower || value > upper || errno == ERANGE) {
            uint32_t data = thread_crt(g);
            if (data)
                wr32(data + 8, 34);
            value = IS("strtoul") ? upper : value < lower ? lower : upper;
        }
        if (arg(g, 1))
            wr32(arg(g, 1), a + (end - str(a)));
        return result(g, (uint32_t)value, 0);
    }
    if (IS("memset")) {
        void *target = game_bytes(g, a, arg(g, 2));
        if (!target)
            return false;
        memset(target, arg(g, 1), arg(g, 2));
        return result(g, a, 0);
    }
    if (IS("_CIfmod") || IS("_CIpow")) {
        double right = fpop(&g->cpu);
        double left = fpop(&g->cpu);
        fpush(&g->cpu, IS("_CIfmod") ? fmod(left, right) : pow(left, right));
        return result(g, 0, 0);
    }
    if (IS("_CIasin") || IS("_CIacos")) {
        double value = fpop(&g->cpu);
        fpush(&g->cpu, IS("_CIasin") ? asin(value) : acos(value));
        return result(g, 0, 0);
    }
    if (IS("ceil") || IS("floor")) {
        double value = rdf64(g->cpu.esp + 4);
        fpush(&g->cpu, IS("ceil") ? ceil(value) : floor(value));
        return result(g, 0, 0);
    }
    if (IS("ldexp")) {
        fpush(&g->cpu, ldexp(rdf64(g->cpu.esp + 4), (int32_t)arg(g, 2)));
        return result(g, 0, 0);
    }
    if (IS("frexp") || IS("modf")) {
        uint32_t output = arg(g, 2);
        bool exponent = IS("frexp");
        if (!output || !game_bytes(g, output, exponent ? 4 : 8))
            return false;
        double value = rdf64(g->cpu.esp + 4), integral;
        int power;
        if (exponent) {
            fpush(&g->cpu, frexp(value, &power));
            wr32(output, power);
        } else {
            fpush(&g->cpu, modf(value, &integral));
            memcpy(guest_pointer(output), &integral, sizeof integral);
        }
        return result(g, 0, 0);
    }
    if (IS("wcslen")) {
        uint32_t n = 0;
        while (n < 0x10000 && rd16(a + 2 * n))
            ++n;
        return n < 0x10000 && result(g, n, 0);
    }
    if (IS("wcsncpy") || IS("wcscpy")) {
        bool bounded = IS("wcsncpy");
        uint32_t source = arg(g, 1), count = bounded ? arg(g, 2) : 0x10000;
        if (count > LOW_SIZE / 2 || (bounded && !game_bytes(g, a, count * 2)))
            return false;
        bool ended = false;
        for (uint32_t i = 0; i < count; ++i) {
            if (!ended && (!source || !game_bytes(g, source, (i + 1) * 2)))
                return false;
            uint16_t value = ended ? 0 : rd16(source + i * 2);
            ended |= value == 0;
            if (!bounded && !game_bytes(g, a, (i + 1) * 2))
                return false;
            wr16(a + i * 2, value);
            if (ended && !bounded)
                return result(g, a, 0);
        }
        return bounded && result(g, a, 0);
    }
    if (IS("wcstombs") || IS("mbstowcs")) {
        uint32_t source = arg(g, 1), limit = a ? arg(g, 2) : 0x10000;
        bool to_wide = IS("mbstowcs");
        for (uint32_t i = 0; i < limit; ++i) {
            uint16_t c = to_wide ? rd8(source + i) : rd16(source + 2 * i);
            if (c > 127)
                return result(g, UINT32_MAX, 0);
            if (a) {
                if (to_wide)
                    wr16(a + 2 * i, c);
                else
                    wr8(a + i, c);
            }
            if (!c)
                return result(g, i, 0);
        }
        return result(g, limit, 0);
    }
    if (IS("_makepath")) {
        const char *drive = arg(g, 1) ? str(arg(g, 1)) : "";
        const char *dir = arg(g, 2) ? str(arg(g, 2)) : "";
        const char *name_part = arg(g, 3) ? str(arg(g, 3)) : "";
        const char *ext = arg(g, 4) ? str(arg(g, 4)) : "";
        size_t drive_size = strlen(drive), dir_size = strlen(dir);
        const char *colon = drive_size && drive[drive_size - 1] != ':' ? ":" : "";
        const char *slash = dir_size && dir[dir_size - 1] != '/' && dir[dir_size - 1] != '\\' ? "\\" : "";
        const char *dot = *ext && *ext != '.' ? "." : "";
        char path[260];
        int n = snprintf(path, sizeof path, "%s%s%s%s%s%s%s", drive, colon, dir, slash, name_part, dot, ext);
        if (n < 0 || (size_t)n >= sizeof path)
            return false;
        memcpy(guest_pointer(a), path, (size_t)n + 1);
        return result(g, 0, 0);
    }
    if (IS("_stricmp"))
        return result(g, strcasecmp(str(a), str(arg(g, 1))), 0);
    if (IS("strncmp"))
        return result(g, strncmp(str(a), str(arg(g, 1)), arg(g, 2)), 0);
    if (IS("strncat")) {
        const char *text = str(arg(g, 1));
        size_t count = strnlen(text, arg(g, 2)), offset = strlen(str(a));
        void *destination = game_bytes(g, a, offset + count + 1);
        if (!destination)
            return false;
        memcpy((char *)destination + offset, text, count);
        ((char *)destination)[offset + count] = 0;
        return result(g, a, 0);
    }
    if (IS("_splitpath")) {
        const char *path = str(a);
        size_t drive_size = path[0] && path[1] == ':' ? 2 : 0;
        const char *dir = path + drive_size, *leaf = dir;
        for (const char *p = dir; *p; ++p)
            if (*p == '/' || *p == '\\')
                leaf = p + 1;
        const char *end = leaf + strlen(leaf), *dot = strrchr(leaf, '.');
        if (!dot)
            dot = end;
        const char *starts[] = {path, dir, leaf, dot};
        const char *ends[] = {dir, leaf, dot, end};
        for (unsigned i = 0; i < 4; ++i) {
            uint32_t out = arg(g, i + 1);
            if (out) {
                size_t n = ends[i] - starts[i];
                memcpy(guest_pointer(out), starts[i], n);
                wr8(out + n, 0);
            }
        }
        return result(g, 0, 0);
    }
    if (IS("memcpy") || IS("memmove") || IS("strncpy")) {
        uint32_t n = arg(g, 2);
        void *target = game_bytes(g, a, n);
        const void *source = game_bytes(g, arg(g, 1), n);
        if (!target || !source)
            return false;
        if (IS("strncpy"))
            strncpy(target, source, n);
        else
            memmove(target, source, n);
        return result(g, a, 0);
    }
    if (IS("printf"))
        return format(g, 0, a, g->cpu.esp + 8, g->log, 0);
    if (IS("fprintf")) {
        FILE *stream = NULL;
        if (a == CRT_IOB + CRT_FILE_SIZE || a == CRT_IOB + 2 * CRT_FILE_SIZE)
            stream = g->log;
        else {
            unsigned slot = file_index(g, a);
            if (slot != MAX_FILES && g->pending_save[slot])
                stream = g->files[slot];
        }
        return stream ? format(g, 0, arg(g, 1), g->cpu.esp + 12, stream, a)
                      : result(g, UINT32_MAX, 0);
    }
    if (IS("sprintf") || IS("vsprintf"))
        return format(g, a, arg(g, 1), IS("vsprintf") ? arg(g, 2) : g->cpu.esp + 12, NULL, 0);
    return false;
    #undef IS
}
