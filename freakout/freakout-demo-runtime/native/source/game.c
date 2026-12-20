#include "game.h"
#include "trace.h"
#include <dirent.h>
#include <errno.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#ifdef __SWITCH__
#include <switch.h>
#else
#include <openssl/sha.h>
#endif

#include "game_data.inc"
#include "interfaces.inc"

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

uint8_t *game_bytes(Game *game, uint32_t address, size_t length)
{
    if (address < LOW_SIZE && length <= LOW_SIZE - address)
        return game->low + address;
    if (address >= RUNTIME_BASE && address - RUNTIME_BASE < RUNTIME_SIZE &&
        length <= RUNTIME_SIZE - (address - RUNTIME_BASE))
        return game->runtime + (address - RUNTIME_BASE);
    return NULL;
}

static uint16_t le16(const uint8_t *p)
{
    return p[0] | p[1] << 8;
}

static uint32_t le32(const uint8_t *p)
{
    return le16(p) | (uint32_t)le16(p + 2) << 16;
}

static bool fits(size_t position, size_t length, size_t limit)
{
    return position <= limit && length <= limit - position;
}

void hash_bytes(const void *data, size_t size, uint8_t digest[32])
{
#ifdef __SWITCH__
    sha256CalculateHash(digest, data, size);
#else
    SHA256(data, size, digest);
#endif
}

void log_hash(FILE *log, const void *data, size_t size)
{
    uint8_t digest[32];
    hash_bytes(data, size, digest);
    for (unsigned i = 0; i < sizeof digest; ++i)
        fprintf(log, "%02x", (unsigned)digest[i]);
}
static bool load_image(Game *game, const Module *module)
{
    FILE *file = open_asset(game, module->name);
    if (!file) {
        fprintf(game->log, "Missing %s\n", module->name);
        return false;
    }
    size_t size = module->size;
    uint8_t *raw = malloc(size);
    bool read = raw && fread(raw, 1, size, file) == size && fgetc(file) == EOF && !ferror(file);
    fclose(file);
    if (!read) {
        free(raw);
        return false;
    }
    uint8_t digest[32];
    hash_bytes(raw, size, digest);
    if (memcmp(digest, module->sha256, sizeof digest)) {
        fprintf(game->log, "Unexpected version of %s\n", module->name);
        free(raw);
        return false;
    }

    // The exact demo modules were validated above. Bounds still govern all copies.
    size_t pe = le32(raw + 0x3c);
    size_t optional = pe + 24;
    size_t count = le16(raw + pe + 6);
    size_t sections = optional + le16(raw + pe + 20);
    size_t image = le32(raw + optional + 56), headers = le32(raw + optional + 60);
    uint8_t *target = game_bytes(game, module->base, image);
    bool valid = target && le32(raw + optional + 28) == module->base &&
                 fits(0, headers, image) && fits(0, headers, size) && fits(sections, count * 40, headers);
    if (valid)
        memcpy(target, raw, headers);
    for (size_t i = 0; valid && i < count; ++i) {
        const uint8_t *section = raw + sections + i * 40;
        uint32_t rva = le32(section + 12), bytes = le32(section + 16), offset = le32(section + 20);
        valid = fits(rva, bytes, image) && fits(offset, bytes, size);
        if (valid && bytes)
            memcpy(target + rva, raw + offset, bytes);
    }
    free(raw);
    return valid;
}

static size_t span_index(const Heap *g, uint32_t start)
{
    size_t lo = 0, hi = g->span_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (g->spans[mid].start < start)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static size_t free_span_index(const Heap *g, uint32_t start, uint32_t size)
{
    size_t lo = 0, hi = g->free_span_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        uint32_t bytes = g->free_spans[mid].size;
        if (bytes < size || (bytes == size && g->free_spans[mid].start < start))
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static void remove_free_span(Heap *g, size_t i)
{
    memmove(g->free_spans + i, g->free_spans + i + 1,
            (--g->free_span_count - i) * sizeof *g->free_spans);
}

static void insert_free_span(Heap *g, uint32_t start, uint32_t size)
{
    size_t i = free_span_index(g, start, size);
    memmove(g->free_spans + i + 1, g->free_spans + i,
            (g->free_span_count++ - i) * sizeof *g->free_spans);
    g->free_spans[i].start = start;
    g->free_spans[i].size = size;
}

static uint32_t heap_allocate(Heap *g, uint32_t size, SpanKind kind)
{
    if (size > LOW_SIZE - HEAP_START)
        return 0;
    size = ((size ? size : 1) + 15) & ~15u;
    size_t fit = free_span_index(g, 0, size);
    if (fit == g->free_span_count) {
        if (g->span_count == MAX_SPANS || size > g->limit - g->top)
            return 0;
        uint32_t address = g->top;
        g->spans[g->span_count++] = (Span){address, size, kind};
        g->top += size;
        ++g->allocations;
        return address;
    }
    uint32_t address = g->free_spans[fit].start;
    size_t index = span_index(g, address);
    Span *span = g->spans + index;
    uint32_t remaining = span->size - size;
    if (remaining && g->span_count == MAX_SPANS)
        return 0;
    ++g->allocations;
    remove_free_span(g, fit);
    *span = (Span){address, size, kind};
    if (remaining) {
        memmove(span + 2, span + 1, (g->span_count++ - index - 1) * sizeof *span);
        span[1] = (Span){address + size, remaining, SPAN_FREE};
        insert_free_span(g, address + size, remaining);
    }
    return address;
}

static bool heap_release(Heap *g, uint32_t address, SpanKind kind)
{
    if (!address)
        return true;
    size_t i = span_index(g, address);
    Span *span = g->spans + i;
    if (i == g->span_count || span->start != address || span->kind != kind)
        return false;
    span->kind = SPAN_FREE;
    if (i && span[-1].kind == SPAN_FREE) {
        --i;
        --span;
        remove_free_span(g, free_span_index(g, span->start, span->size));
        span->size += span[1].size;
        memmove(span + 1, span + 2, (--g->span_count - i - 1) * sizeof *span);
    }
    if (i + 1 < g->span_count && span[1].kind == SPAN_FREE) {
        remove_free_span(g, free_span_index(g, span[1].start, span[1].size));
        span->size += span[1].size;
        memmove(span + 1, span + 2, (--g->span_count - i - 1) * sizeof *span);
    }
    if (i + 1 == g->span_count) {
        g->top = span->start;
        --g->span_count;
    } else {
        insert_free_span(g, span->start, span->size);
    }
    return true;
}

uint32_t allocate(Game *g, uint32_t size)
{
    return heap_allocate(&g->heap, size, SPAN_GUEST);
}

uint32_t reallocate(Game *g, uint32_t address, uint32_t size)
{
    if (!address)
        return allocate(g, size);
    Heap *heap = &g->heap;
    size_t i = span_index(heap, address);
    if (i == heap->span_count || heap->spans[i].start != address || heap->spans[i].kind != SPAN_GUEST)
        return 0;
    if (!size) {
        heap_release(heap, address, SPAN_GUEST);
        return 0;
    }
    uint32_t previous = heap->spans[i].size;
    if (size <= previous)
        return address;
    uint32_t next = heap_allocate(heap, size, SPAN_GUEST);
    if (!next)
        return 0;
    memcpy(guest_pointer(next), guest_pointer(address), previous);
    heap_release(heap, address, SPAN_GUEST);
    return next;
}

uint32_t resource_allocate(Game *g, uint32_t size)
{
    uint32_t address = heap_allocate(&g->resources, size, SPAN_RESOURCE);
    if (address)
        return address;
    address = heap_allocate(&g->heap, size, SPAN_RESOURCE);
    if (address && !g->resource_spill_reported) {
        fprintf(g->log, "DX9 resource uses free guest heap at Present #%u (%u bytes)\n", g->presents, size);
        g->resource_spill_reported = true;
    }
    return address;
}

bool release(Game *g, uint32_t address)
{
    Heap *heap = address < RESOURCE_HEAP_START ? &g->heap : &g->resources;
    return heap_release(heap, address, SPAN_RESOURCE);
}

bool guest_release(Game *g, uint32_t address)
{
    return heap_release(&g->heap, address, SPAN_GUEST);
}

uint32_t arg(Game *game, unsigned index)
{
    return rd32(game->cpu.esp + 4 + 4 * index);
}

bool result(Game *game, uint32_t eax, unsigned pop)
{
    CPU *c = &game->cpu;
    c->eip = rd32(c->esp);
    c->esp += 4 + pop;
    c->eax = eax;
    return true;
}

uint32_t add_import(Game *game, const char *dll, const char *name)
{
    if (game->import_count == MAX_IMPORTS)
        return 0;
    uint32_t address = API_BASE + 16 * game->import_count;
    game->imports[game->import_count++] = (Import){dll, name};
    return address;
}

uint32_t make_interface(Game *game, const Methods *methods)
{
    uint32_t object = resource_allocate(game, 4);
    if (!object)
        return 0;
    for (size_t i = 0; i < game->vtable_count; ++i) {
        if (game->vtables[i].methods == methods) {
            wr32(object, game->vtables[i].address);
            return object;
        }
    }
    if (game->vtable_count == COUNT(game->vtables) || methods->count > MAX_IMPORTS - game->import_count) {
        release(game, object);
        return 0;
    }
    uint32_t table = resource_allocate(game, 4 * methods->count);
    if (!table) {
        release(game, object);
        return 0;
    }
    wr32(object, table);
    for (size_t i = 0; i < methods->count; ++i) {
        if (methods == &d3d_device && methods->names[i])
            game->device_ops[game->import_count] = device_operation(methods->names[i]);
        wr32(table + 4 * i, add_import(game, methods->dll, methods->names[i]));
    }
    game->vtables[game->vtable_count].methods = methods;
    game->vtables[game->vtable_count++].address = table;
    return object;
}

bool asset_path(const Game *game, const char *name, char path[1024])
{
    size_t length = strlen(game->assets);
    if (length + 2 >= 1024 || *name == '/' || *name == '\\')
        return false;
    memcpy(path, game->assets, length);
    path[length++] = '/';
    while (*name) {
        size_t count = strcspn(name, "/\\:");
        if (!count || name[count] == ':' ||
            (count == 2 && !memcmp(name, "..", 2)) || length + count + 1 >= 1024)
            return false;
        if (count != 1 || *name != '.') {
            memcpy(path + length, name, count);
            length += count;
            if (name[count])
                path[length++] = '/';
        }
        name += count;
        while (*name == '/' || *name == '\\')
            ++name;
    }
    path[length] = 0;
    return true;
}

FILE *open_asset(const Game *game, const char *name)
{
    char path[1024];
    if (!asset_path(game, name, path)) {
        errno = EINVAL;
        return NULL;
    }
    FILE *file = fopen(path, "rb");
    if (file || errno != ENOENT)
        return file;

    char resolved[1024];
    size_t root = strlen(game->assets), length = root;
    memcpy(resolved, game->assets, root + 1);
    for (const char *part = path + root + 1; *part;) {
        size_t count = strcspn(part, "/");
        DIR *directory = opendir(resolved);
        if (!directory)
            return NULL;
        char candidate[1024] = {0};
        unsigned matches = 0;
        struct dirent *item;
        errno = 0;
        while ((item = readdir(directory))) {
            if (strlen(item->d_name) != count || strncasecmp(item->d_name, part, count))
                continue;
            memcpy(candidate, item->d_name, count + 1);
            ++matches;
            if (!memcmp(item->d_name, part, count)) {
                matches = 1;
                break;
            }
        }
        int error = errno;
        closedir(directory);
        if (error || matches != 1) {
            errno = error ? error : matches ? EEXIST : ENOENT;
            return NULL;
        }
        if (length + count + 1 >= sizeof resolved) {
            errno = ENAMETOOLONG;
            return NULL;
        }
        resolved[length++] = '/';
        memcpy(resolved + length, candidate, count + 1);
        length += count;
        part += count + (part[count] != 0);
    }
    return fopen(resolved, "rb");
}

bool game_init(Game *game, const char *assets, FILE *log)
{
    game->assets = assets;
    game->log = log;
    game->low = calloc(1, LOW_SIZE);
    if (!game->low) {
        int error = errno;
        game->stop = "guest allocation failed (low memory)";
        fprintf(log, "Allocation failed region=guest bytes=%u errno=%d\n", (unsigned)LOW_SIZE, error);
        return false;
    }
    game->runtime = calloc(1, RUNTIME_SIZE);
    if (!game->runtime) {
        int error = errno;
        game->stop = "guest allocation failed (CRT)";
        fprintf(log, "Allocation failed region=CRT bytes=%u errno=%d\n", (unsigned)RUNTIME_SIZE, error);
        return false;
    }
    for (size_t i = 0; i < COUNT(modules); ++i)
        if (!load_image(game, &modules[i])) {
            game->stop = "could not load the verified Windows modules";
            return false;
        }
    memcpy(game->imports, initial_imports, sizeof initial_imports);
    game->import_count = COUNT(initial_imports);
    for (size_t i = 0; i < COUNT(bindings); ++i) {
        uint8_t *slot = game_bytes(game, bindings[i].slot, 4);
        if (!slot) {
            game->stop = "IAT entry out of bounds";
            return false;
        }
        memcpy(slot, &bindings[i].target, 4);
    }
    uint32_t command = COMMAND, except = UINT32_MAX;
    memcpy(game->low, &except, 4);
    memcpy(game->low + BSS, &command, 4);
    memcpy(game->low + COMMAND, "FreakOut.exe", sizeof "FreakOut.exe");
    memcpy(game->low + ARGV, &command, 4);
    memcpy(game->low + BSS + 0x402, ctype_table, sizeof ctype_table);
    const uint32_t stream_flags[] = {1, 2, 6};
    for (unsigned i = 0; i < COUNT(stream_flags); ++i) {
        uint32_t fields[] = {stream_flags[i], i};
        memcpy(game->low + CRT_IOB + i * CRT_FILE_SIZE + 12, fields, sizeof fields);
    }
    game->heap.top = HEAP_START;
    game->heap.limit = RESOURCE_HEAP_START;
    game->resources.top = RESOURCE_HEAP_START;
    game->resources.limit = LOW_SIZE;
    game->cpu.esp = STACK;
#ifdef FO_X87_RC
    game->cpu.fo_control = 0x9001fu;
#endif
    game->cpu.eip = FO_PE_ENTRY;
    game->random = 1;
    game->thread_count = 1;
    return true;
}

static bool next_constructor(Game *game)
{
    if (!game->ctor_count)
        return false;
    Constructors *list = &game->ctors[game->ctor_count - 1];
    while (list->next < list->end) {
        uint32_t function = rd32(list->next);
        list->next += 4;
        if (function) {
            game->cpu.esp = list->stack;
            wr32(list->stack, CTOR_GATE);
            game->cpu.eip = function;
            return true;
        }
    }
    game->cpu.eip = list->ret;
    game->cpu.esp = list->stack + 4;
    game->ctor_count--;
    return true;
}

static bool skin_hook(uint32_t address)
{
    return FO_SKIN_DEFORM && (address == FO_SKIN_DEFORM || address == FO_SKIN_MATRICES);
}

static bool dispatch_import(Game *game, unsigned slot)
{
    // A device vtable is immutable for the life of this guest. Keep the
    // normal import accounting, scheduler and tracing in game_step.
    if (game->device_ops[slot]) {
        ++game->stats.direct_calls;
        return device_direct(game, game->device_ops[slot]);
    }
    const Import *call = &game->imports[slot];
    static bool (*const handlers[])(Game *, const Import *) = {
        d3d_dispatch, input_dispatch, thread_dispatch, win32_dispatch,
        crt_dispatch, media_dispatch, file_dispatch,
    };
    unsigned cached = game->import_handlers[slot];
    if (cached && handlers[cached - 1](game, call))
        return true;
    if (!cached && !strcmp(call->name, "_initterm") && game->ctor_count < MAX_CTORS) {
        uint32_t first = arg(game, 0), end = arg(game, 1), stack = game->cpu.esp;
        game->ctors[game->ctor_count++] = (Constructors){first, end, stack, rd32(stack)};
        return next_constructor(game);
    }
    for (unsigned i = 0; i < COUNT(handlers); ++i) {
        if (cached != i + 1 && handlers[i](game, call)) {
            game->import_handlers[slot] = i + 1;
            return true;
        }
    }
    return false;
}

bool game_step(Game *game)
{
    game->recent[game->recent_count++ % COUNT(game->recent)] = game->cpu.eip;
    if (skin_hook(game->cpu.eip))
        skin_observe(game);
    // WinMain is recognized in the generated dispatcher once without skipping its body.
    uint64_t sampled = game->sample_cpu ? native_now_ns() : 0;
#ifdef FO_STEAM_GPU_TEST
    if (fo_trace_active)
        trace_resume(game->current_thread);
#endif
    uint32_t address = advance(game->low, game->runtime, &game->cpu);
#ifdef FO_STEAM_GPU_TEST
    if (fo_trace_active)
        trace_pause(address, game->cpu.esp);
#endif
    if (game->sample_cpu) {
        uint64_t now = native_now_ns();
        game->sampled_guest_ns += now - sampled;
        sampled = now;
    }
    if (!address || (skin_hook(address) && has_block(address)))
        return true;
    if (address == FO_WINMAIN && !game->winmain && has_block(address)) {
        game->winmain = true;
        fprintf(game->log, "WinMain(%08x, %08x, %s, %u)\n",
                arg(game, 0), arg(game, 1), guest_pointer(arg(game, 2)), arg(game, 3));
        fflush(game->log);
        return true;
    }
    if (address == THREAD_RETURN) {
        game->threads[game->current_thread].exited = true;
        return switch_thread(game);
    }
    if (address == CTOR_GATE && next_constructor(game))
        return true;
    if (address == AUDIO_RETURN && game->audio_callback_active) {
        game->audio_callback_active = false;
        game->cpu = game->audio_callback_cpu;
        return true;
    }
    if (address == WINDOW_RETURN)
        return window_return(game);
    if (address == INPUT_ENUM_RETURN)
        return input_enum_return(game);
    if (address >= API_BASE && !(address & 15) && (address - API_BASE) / 16 < game->import_count) {
        unsigned slot = (address - API_BASE) / 16;
        game->calls++;
#ifdef FO_STEAM_GPU_TEST
        ++game->api_counts[slot];
#endif
        unsigned previous = game->current_thread;
        bool handled = dispatch_import(game, slot);
        if (game->sample_cpu) {
            uint64_t elapsed = native_now_ns() - sampled;
            game->sampled_import_ns += elapsed;
#ifdef FO_STEAM_GPU_TEST
            if (fo_trace_active)
                trace_api(slot, elapsed);
#endif
        }
        if (game->process_exited)
            return false;
        if (handled) {
            if (game->thread_count > 1 && previous == game->current_thread && ++game->import_slice >= 8192) {
                ++game->clock;
                return switch_thread(game);
            }
            return true;
        }
        const Import *call = &game->imports[slot];
        fprintf(game->log, "Unhandled import %s!%s at %08x from %08x\n",
                call->dll, call->name, address, rd32(game->cpu.esp));
    } else {
        fprintf(game->log, "Untranslated code at %08x esp=%08x\n", address, game->cpu.esp);
    }
    fprintf(game->log, "Guest stop at Present #%u, thread %u, eip=%08x esp=%08x ebp=%08x\n",
            game->presents, game->current_thread, game->cpu.eip, game->cpu.esp, game->cpu.ebp);
    fputs("Recent dispatcher entries:", game->log);
    unsigned count = game->recent_count < COUNT(game->recent) ? game->recent_count : COUNT(game->recent);
    for (unsigned i = game->recent_count - count; i < game->recent_count; ++i)
        fprintf(game->log, " %08x", game->recent[i % COUNT(game->recent)]);
    fputc('\n', game->log);
    fflush(game->log);
    if (!game->stop)
        game->stop = "runtime stopped";
    return false;
}

void game_close(Game *game)
{
    for (size_t i = 0; i < MAX_FILES; ++i)
        if (game->files[i])
            fclose(game->files[i]);
    for (size_t i = 0; i < MAX_FILES; ++i) {
        free(game->file_memory[i]);
        if (game->pending_save[i])
            unlink(game->pending_save[i]);
        free(game->pending_save[i]);
        free(game->save_path[i]);
    }
    file_close_all(game);
    media_close(game);
    audio_bank_close(game);
    render_close(game);
    for (unsigned i = 0; i < MAX_PROGRAMS; ++i)
        free(game->programs[i].shader);
    for (unsigned i = 0; i < MAX_TEXTURES; ++i)
        for (unsigned j = 0; j < game->textures[i].levels; ++j) {
            free(game->textures[i].mip[j].decoded);
            free(game->textures[i].mip[j].depth_samples);
            free(game->textures[i].mip[j].stencil_samples);
        }
    for (unsigned i = 0; i < MAX_SURFACES; ++i) {
        free(game->surfaces[i].image.decoded);
        free(game->surfaces[i].image.depth_samples);
        free(game->surfaces[i].image.stencil_samples);
    }
    free(game->pixels);
    free(game->depth_pixels);
    free(game->depth.stencil_samples);
    free(game->low);
    free(game->runtime);
}
