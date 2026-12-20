#include "gpu.h"
#ifdef __SWITCH__
#include <deko3d.h>
#include "command_state.h"
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include "freakout_texture.h"

enum {
    COMMAND_BYTES = 1024 * 1024, UPLOAD_BYTES = 16 * 1024 * 1024,
    MAX_GPU_TEXTURES = MAX_TEXTURES + MAX_SURFACES, SAMPLER_COUNT = 3 * 3 * 2 * 2 * 3,
    HD_WIDTH = 1280, HD_HEIGHT = 720, FRAME_COUNT = 2, GEOMETRY_CACHE_SIZE = 256, TEXTURE_CACHE_SIZE = 1024,
};
static const uint32_t upload_flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;

typedef struct { int source; const char *name; const uint8_t *bytes; size_t size; } GpuCode;
#include "gpu_shaders.inc"
#define COUNT(a) (sizeof(a) / sizeof *(a))
typedef struct {
    DkMemBlock memory;
    DkImage image;
    const Surface *surface;
    uint32_t generations[MAX_MIPS], checked_generation;
    unsigned width, height, levels;
    DkImageFormat format;
    bool target, rendered;
    unsigned retire_arena, id, last_frame;
} GpuTexture;

typedef struct {
    DkMemBlock memory;
    DkImage image;
    Surface *surface;
    unsigned width, height;
    DkImageFormat format;
    bool rendered;
    unsigned retire_arena, id, last_frame;
} GpuDepth;

typedef struct {
    const void *vertices, *indices;
    uint64_t vertex_revision, index_revision;
    unsigned count, stride, index_count, index_size, minimum;
    unsigned epoch, offset;
} GpuGeometryUpload;

typedef struct { uint64_t payload, timestamp; } GpuReport;
typedef struct { GpuReport start, end; } GpuTimer;
typedef struct {
    uint64_t ns;
    unsigned frame, lists;
    bool valid;
} GpuTiming;

typedef struct ExtraCommands {
    struct ExtraCommands *next;
    DkMemBlock block;
} ExtraCommands;

typedef struct {
    unsigned valid, pair[2];
    DkViewport viewport;
    DkRasterizerState raster;
    DkDepthStencilState depth;
    DkColorState color;
    DkBlendState blend;
    DkColorWriteState mask;
    DkVtxAttribState attributes[16];
    unsigned attribute_count, stride;
} RecordedState;

struct NativeGpu {
    RecordedState recorded;
    Game *owner;
    ExtraCommands *extras[FRAME_COUNT];
    unsigned extensions, retired, reclaimed, serial;
    uint64_t allocated, high_water;
    unsigned submitted[FRAME_COUNT];
    DkDevice device;
    DkQueue queue;
    DkSwapchain swapchain;
    DkCmdBuf commands;
    DkMemBlock commands_memory, upload, readback, code, descriptors, color_memory, depth_memory;
    DkMemBlock output_memory[FRAME_COUNT], timers;
    GpuTiming timing[FRAME_COUNT];
    DkImage color, depth, output[FRAME_COUNT];
    DkImageFormat main_depth_format;
    DkFence frame_fences[FRAME_COUNT];
    bool frame_pending[FRAME_COUNT];
    bool target_initialized;
    DkShader programs[COUNT(gpu_programs)];
    GpuTexture textures[MAX_GPU_TEXTURES];
    unsigned texture_cache[TEXTURE_CACHE_SIZE];
    GpuGeometryUpload geometry[GEOMETRY_CACHE_SIZE];
    GpuDepth offscreen_depth[MAX_SURFACES];
    const DkImage *target_color, *target_depth;
    DkScissor target_area;
    bool target_alpha, target_dirty;
    unsigned scene_x, scene_y, scene_width, scene_height;
    unsigned arena, cursor, upload_epoch, submitted_draws, frames, vertex_shader_draws;
    unsigned offscreen_draws, synchronous_submits;
    uint64_t idle_ns, upload_flush_bytes;
    unsigned main_depth_draws, main_color_clears;
    uint32_t main_clear_color;
#ifdef FO_STEAM_GPU_TEST
    bool vertex_program_seen[COUNT(gpu_programs)];
#endif
    uint64_t geometry_bytes, reused_geometry_bytes, expanded_bytes, compressed_uploads, rgba_uploads;
    unsigned mip_uploads;
};

static unsigned align_up(unsigned size, unsigned alignment)
{
    return (size + alignment - 1) & ~(alignment - 1);
}

static DkMemBlock memory(struct NativeGpu *gpu, unsigned size, unsigned flags)
{
    DkMemBlockMaker maker;
    dkMemBlockMakerDefaults(&maker, gpu->device, align_up(size, DK_MEMBLOCK_ALIGNMENT));
    maker.flags = flags;
    DkMemBlock block = dkMemBlockCreate(&maker);
    if (block) {
        gpu->allocated += dkMemBlockGetSize(block);
        if (gpu->allocated > gpu->high_water)
            gpu->high_water = gpu->allocated;
    } else {
        fprintf(gpu->owner->log, "GPU allocation failed #%u requested=%u current=%llu\n",
                gpu->owner->presents + 1, size, (unsigned long long)gpu->allocated);
        fflush(gpu->owner->log);
    }
    return block;
}

static void destroy_block(struct NativeGpu *gpu, DkMemBlock block)
{
    gpu->allocated -= dkMemBlockGetSize(block);
    dkMemBlockDestroy(block);
}

// deko3d asks for more storage while a list is being recorded. Submitting or
// clearing that list inside the callback would invalidate the writer.
static void extend_commands(void *user, DkCmdBuf commands, size_t minimum)
{
    struct NativeGpu *gpu = user;
    ExtraCommands *page = minimum <= UINT32_MAX - DK_MEMBLOCK_ALIGNMENT ?
                          malloc(sizeof *page) : NULL;
    if (page) {
        page->block = memory(gpu, minimum > COMMAND_BYTES ? (unsigned)minimum : COMMAND_BYTES, upload_flags);
        if (page->block) {
            page->next = gpu->extras[gpu->arena];
            gpu->extras[gpu->arena] = page;
            dkCmdBufAddMemory(commands, page->block, 0, dkMemBlockGetSize(page->block));
            if (++gpu->extensions == 1) {
                fprintf(gpu->owner->log, "GPU first extension #%u arena=%u requested=%zu bytes=%u\n",
                        gpu->owner->presents + 1, gpu->arena, minimum, dkMemBlockGetSize(page->block));
                fflush(gpu->owner->log);
            }
            return;
        }
        free(page);
    }
    // deko3d has no recoverable error return for this callback.
    fprintf(gpu->owner->log, "GPU command storage exhausted #%u arena=%u requested=%zu\n",
            gpu->owner->presents + 1, gpu->arena, minimum);
    fflush(gpu->owner->log);
}

static void reclaim(struct NativeGpu *gpu, unsigned arena)
{
    while (gpu->extras[arena]) {
        ExtraCommands *page = gpu->extras[arena];
        gpu->extras[arena] = page->next;
        destroy_block(gpu, page->block);
        free(page);
    }
    if (!gpu->retired)
        return;
    for (unsigned i = 0; i < MAX_GPU_TEXTURES; ++i) {
        GpuTexture *entry = &gpu->textures[i];
        if (entry->retire_arena == arena + 1) {
            if (entry->memory)
                destroy_block(gpu, entry->memory);
            *entry = (GpuTexture){0};
            --gpu->retired;
            ++gpu->reclaimed;
        }
    }
    for (unsigned i = 0; i < MAX_SURFACES; ++i) {
        GpuDepth *entry = &gpu->offscreen_depth[i];
        if (entry->retire_arena == arena + 1) {
            if (entry->memory)
                destroy_block(gpu, entry->memory);
            *entry = (GpuDepth){0};
            --gpu->retired;
            ++gpu->reclaimed;
        }
    }
}

static DkMemBlock image_levels(struct NativeGpu *gpu, DkImage *target, unsigned width, unsigned height,
                              unsigned levels, DkImageFormat format, unsigned usage)
{
    DkImageLayoutMaker maker;
    dkImageLayoutMakerDefaults(&maker, gpu->device);
    maker.dimensions[0] = width;
    maker.dimensions[1] = height;
    maker.mipLevels = levels;
    maker.format = format;
    maker.flags = usage;
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &maker);
    DkMemBlock storage = memory(gpu, dkImageLayoutGetSize(&layout),
                               DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image);
    if (storage)
        dkImageInitialize(target, &layout, storage, 0);
    return storage;
}

static DkMemBlock image(struct NativeGpu *gpu, DkImage *target, unsigned width, unsigned height,
                       DkImageFormat format, unsigned usage)
{
    return image_levels(gpu, target, width, height, 1, format, usage);
}

static unsigned sampler_offset(void)
{
    return align_up(MAX_GPU_TEXTURES * sizeof(DkImageDescriptor), DK_IMAGE_DESCRIPTOR_ALIGNMENT);
}

static void bind_target(struct NativeGpu *gpu)
{
    gpu->recorded.valid = 0;
    ++gpu->owner->stats.target_binds;
    DkImageView color, depth;
    dkImageViewDefaults(&color, gpu->target_color);
    if (gpu->target_depth)
        dkImageViewDefaults(&depth, gpu->target_depth);
    dkCmdBufBindRenderTarget(gpu->commands, &color, gpu->target_depth ? &depth : NULL);
    dkCmdBufSetScissors(gpu->commands, 0, &gpu->target_area, 1);
    gpu->target_dirty = false;
}

static DkImageFormat depth_format(const Surface *surface)
{
    return surface->format == D3D_DEPTH24_STENCIL8 ? DkImageFormat_Z24S8 : DkImageFormat_ZF32;
}

static bool time_frame(const struct NativeGpu *gpu)
{
    return gpu->timers && gpu->frames % 30 == 29;
}

static void report_time(struct NativeGpu *gpu, bool end)
{
    DkGpuAddr address = dkMemBlockGetGpuAddr(gpu->timers) + gpu->arena * sizeof(GpuTimer);
    if (end) {
        address += sizeof(GpuReport);
        dkCmdBufBarrier(gpu->commands, DkBarrier_Full, 0);
    }
    dkCmdBufReportCounter(gpu->commands, end ? DkCounter_Timestamp : DkCounter_TimestampPipelineTop, address);
}

static void accumulate_gpu_time(struct NativeGpu *gpu)
{
    const GpuTimer *timers = dkMemBlockGetCpuAddr(gpu->timers);
    const GpuTimer *timer = &timers[gpu->arena];
    GpuTiming *sample = &gpu->timing[gpu->arena];
    bool valid = timer->start.timestamp && timer->end.timestamp >= timer->start.timestamp;
    sample->valid = valid && (!sample->lists || sample->valid);
    if (valid)
        sample->ns += dkTimestampToNs(timer->end.timestamp - timer->start.timestamp);
    ++sample->lists;
}

static void begin(struct NativeGpu *gpu)
{
    ++gpu->upload_epoch;
    dkCmdBufClear(gpu->commands);
    dkCmdBufAddMemory(gpu->commands, gpu->commands_memory, gpu->arena * COMMAND_BYTES, COMMAND_BYTES);
    // The CPU has reclaimed this arena after its fence. Discard GPU cache lines
    // left by the previous contents before fetching the new streams and uniforms.
    dkCmdBufBarrier(gpu->commands, DkBarrier_Full, DkInvalidateFlags_Shader | DkInvalidateFlags_L2Cache);
    bind_target(gpu);
    if (!gpu->target_initialized) {
        const DkScissor full = {0, 0, HD_WIDTH, HD_HEIGHT};
        const float black[] = {0, 0, 0, 1};
        dkCmdBufSetScissors(gpu->commands, 0, &full, 1);
        dkCmdBufClearColor(gpu->commands, 0, DkColorMask_RGBA, black);
        dkCmdBufClearDepthStencil(gpu->commands, true, 1.f, gpu->main_depth_format == DkImageFormat_Z24S8 ? 255 : 0, 0);
        gpu->target_initialized = true;
    }
    dkCmdBufSetScissors(gpu->commands, 0, &gpu->target_area, 1);
    DkGpuAddr descriptors = dkMemBlockGetGpuAddr(gpu->descriptors);
    dkCmdBufBindImageDescriptorSet(gpu->commands, descriptors, MAX_GPU_TEXTURES);
    dkCmdBufBindSamplerDescriptorSet(gpu->commands, descriptors + sampler_offset(), SAMPLER_COUNT);
    if (time_frame(gpu))
        report_time(gpu, false);
}

static bool submit_commands(struct NativeGpu *gpu)
{
    if (dkQueueIsInErrorState(gpu->queue))
        return false;
    if (gpu->cursor && dkMemBlockFlushCpuCache(gpu->upload, gpu->arena * UPLOAD_BYTES, gpu->cursor) != DkResult_Success)
        return false;
    DkCmdList list = dkCmdBufFinishList(gpu->commands);
    if (!list)
        return false;
    gpu->upload_flush_bytes += gpu->cursor;
    if (!gpu->serial && !gpu->synchronous_submits) {
        fprintf(gpu->owner->log, "GPU first submit #%u arena=%u uploads=%u\n",
                gpu->owner->presents + 1, gpu->arena, gpu->cursor);
        fflush(gpu->owner->log);
    }
    dkQueueSubmitCommands(gpu->queue, list);
    return !dkQueueIsInErrorState(gpu->queue);
}

static bool submit(struct NativeGpu *gpu)
{
    bool timed = time_frame(gpu);
    if (timed)
        report_time(gpu, true);
    if (!submit_commands(gpu))
        return false;
    ++gpu->synchronous_submits;
    uint64_t idle = native_now_ns();
    dkQueueWaitIdle(gpu->queue);
    gpu->idle_ns += native_now_ns() - idle;
    if (dkQueueIsInErrorState(gpu->queue))
        return false;
    if (timed)
        accumulate_gpu_time(gpu);
    dkCmdBufClear(gpu->commands);
    for (unsigned i = 0; i < FRAME_COUNT; ++i)
        reclaim(gpu, i);
    gpu->cursor = 0;
    begin(gpu);
    return true;
}

static bool create_output(struct NativeGpu *gpu)
{
    const DkImage *images[FRAME_COUNT];
    for (unsigned i = 0; i < FRAME_COUNT; ++i) {
        gpu->output_memory[i] = image(gpu, &gpu->output[i], HD_WIDTH, HD_HEIGHT,
                                      DkImageFormat_RGBA8_Unorm,
                                      DkImageFlags_UsagePresent | DkImageFlags_UsageRender);
        if (!gpu->output_memory[i])
            return false;
        images[i] = &gpu->output[i];
    }
    DkSwapchainMaker swapchain;
    dkSwapchainMakerDefaults(&swapchain, gpu->device, nwindowGetDefault(), images, FRAME_COUNT);
    gpu->swapchain = dkSwapchainCreate(&swapchain);
    return gpu->swapchain != NULL;
}

static bool init_programs(struct NativeGpu *gpu)
{
    unsigned bytes = DK_SHADER_CODE_UNUSABLE_SIZE;
    for (unsigned i = 0; i < COUNT(gpu_programs); ++i)
        bytes += align_up(gpu_programs[i].size, DK_SHADER_CODE_ALIGNMENT);
    gpu->code = memory(gpu, bytes, upload_flags | DkMemBlockFlags_Code);
    if (!gpu->code)
        return false;
    uint8_t *destination = dkMemBlockGetCpuAddr(gpu->code);
    unsigned offset = 0;
    for (unsigned i = 0; i < COUNT(gpu_programs); ++i) {
        memcpy(destination + offset, gpu_programs[i].bytes, gpu_programs[i].size);
        DkShaderMaker maker;
        dkShaderMakerDefaults(&maker, gpu->code, offset);
        dkShaderInitialize(&gpu->programs[i], &maker);
        if (!dkShaderIsValid(&gpu->programs[i]))
            return false;
        DkStage stage = dkShaderGetStage(&gpu->programs[i]);
        if ((stage != DkStage_Vertex && stage != DkStage_Fragment) ||
            (gpu_programs[i].source < 0 && stage != (i ? DkStage_Fragment : DkStage_Vertex)))
            return false;
        offset += align_up(gpu_programs[i].size, DK_SHADER_CODE_ALIGNMENT);
    }
    return true;
}

static void debug_message(void *user, const char *context, DkResult result, const char *message)
{
    Game *game = user;
    if (message) {
        fprintf(game->log, "deko3d at Present #%u, guest PC %08x (%s, result %u): %s\n",
                game->presents, game->cpu.eip, context ? context : "device", (unsigned)result, message);
        fflush(game->log);
    }
}

bool gpu_start(Game *game)
{
    if (game->back.format != 22 || !game->raster_divisor)
        return false;
    struct NativeGpu *gpu = calloc(1, sizeof *gpu);
    if (!gpu)
        return false;
    game->gpu = gpu;
    gpu->owner = game;
    gpu->scene_width = HD_WIDTH;
    gpu->scene_height = HD_WIDTH * game->back.height / game->back.width;
    if (gpu->scene_height > HD_HEIGHT) {
        gpu->scene_height = HD_HEIGHT;
        gpu->scene_width = HD_HEIGHT * game->back.width / game->back.height;
    }
    gpu->scene_x = (HD_WIDTH - gpu->scene_width) / 2;
    gpu->scene_y = (HD_HEIGHT - gpu->scene_height) / 2;
    gpu->target_color = &gpu->color;
    gpu->target_depth = &gpu->depth;
    gpu->target_area = (DkScissor){gpu->scene_x, gpu->scene_y, gpu->scene_width, gpu->scene_height};
    DkDeviceMaker device;
    dkDeviceMakerDefaults(&device);
    device.userData = game;
    device.cbDebug = debug_message;
    gpu->device = dkDeviceCreate(&device);
    if (!gpu->device)
        goto fail;
    DkQueueMaker queue;
    dkQueueMakerDefaults(&queue, gpu->device);
    queue.flags = DkQueueFlags_Graphics;
    DkCmdBufMaker commands;
    dkCmdBufMakerDefaults(&commands, gpu->device);
    commands.userData = gpu;
    commands.cbAddMem = extend_commands;
    gpu->queue = dkQueueCreate(&queue);
    gpu->commands = dkCmdBufCreate(&commands);
    gpu->commands_memory = memory(gpu, COMMAND_BYTES * FRAME_COUNT, upload_flags);
    gpu->upload = memory(gpu, UPLOAD_BYTES * FRAME_COUNT, DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuCached);
    gpu->descriptors = memory(gpu, sampler_offset() + SAMPLER_COUNT * sizeof(DkSamplerDescriptor), upload_flags);
    gpu->color_memory = image(gpu, &gpu->color, HD_WIDTH, HD_HEIGHT, DkImageFormat_RGBA8_Unorm,
                              DkImageFlags_UsageRender);
    gpu->main_depth_format = depth_format(&game->depth);
    gpu->depth_memory = image(gpu, &gpu->depth, HD_WIDTH, HD_HEIGHT, gpu->main_depth_format,
                              DkImageFlags_UsageRender);
    if (!gpu->queue || !gpu->commands || !gpu->commands_memory || !gpu->upload ||
        !gpu->descriptors || !gpu->color_memory || !gpu->depth_memory || !init_programs(gpu))
        goto fail;

    uint8_t *table = dkMemBlockGetCpuAddr(gpu->descriptors);
    for (unsigned i = 0; i < SAMPLER_COUNT; ++i) {
        const DkWrapMode wrap[] = {DkWrapMode_Repeat, DkWrapMode_MirroredRepeat, DkWrapMode_ClampToEdge};
        DkSampler sampler;
        dkSamplerDefaults(&sampler);
        sampler.wrapMode[0] = wrap[i % 3];
        sampler.wrapMode[1] = wrap[(i / 3) % 3];
        sampler.minFilter = (i / 9) & 1 ? DkFilter_Linear : DkFilter_Nearest;
        sampler.magFilter = (i / 18) & 1 ? DkFilter_Linear : DkFilter_Nearest;
        sampler.mipFilter = DkMipFilter_None + i / 36;
        DkSamplerDescriptor descriptor;
        dkSamplerDescriptorInitialize(&descriptor, &sampler);
        memcpy(table + sampler_offset() + i * sizeof descriptor, &descriptor, sizeof descriptor);
    }
#ifdef FO_STEAM_GPU_TEST
    gpu->timers = memory(gpu, FRAME_COUNT * sizeof(GpuTimer),
                         DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuUncached);
#endif
    begin(gpu);
    fprintf(game->log, "Live deko3d initialized: %ux%u output, %ux%u game viewport\n",
            HD_WIDTH, HD_HEIGHT, gpu->scene_width, gpu->scene_height);
    return true;
fail:
    gpu_close(game);
    return false;
}

void gpu_close(Game *game)
{
    struct NativeGpu *gpu = game->gpu;
    if (!gpu)
        return;
    if (gpu->expanded_bytes)
        fprintf(game->log, "GPU geometry: %llu bytes uploaded, %llu bytes reused, %llu with expanded triangles\n",
                (unsigned long long)gpu->geometry_bytes, (unsigned long long)gpu->reused_geometry_bytes,
                (unsigned long long)gpu->expanded_bytes);
    if (gpu->compressed_uploads || gpu->rgba_uploads)
        fprintf(game->log, "deko3d texture uploads: %llu compressed bytes, %llu RGBA bytes, %u mip uploads\n",
                (unsigned long long)gpu->compressed_uploads, (unsigned long long)gpu->rgba_uploads,
                gpu->mip_uploads);
    if (gpu->queue)
        dkQueueWaitIdle(gpu->queue);
    if (gpu->timers)
        destroy_block(gpu, gpu->timers);
    if (gpu->swapchain)
        dkSwapchainDestroy(gpu->swapchain);
    if (gpu->commands)
        dkCmdBufDestroy(gpu->commands);
    if (gpu->queue)
        dkQueueDestroy(gpu->queue);
    for (unsigned i = 0; i < FRAME_COUNT; ++i)
        reclaim(gpu, i);
    for (unsigned i = 0; i < MAX_GPU_TEXTURES; ++i)
        if (gpu->textures[i].memory)
            destroy_block(gpu, gpu->textures[i].memory);
    for (unsigned i = 0; i < COUNT(gpu->offscreen_depth); ++i)
        if (gpu->offscreen_depth[i].memory)
            destroy_block(gpu, gpu->offscreen_depth[i].memory);
    for (unsigned i = 0; i < FRAME_COUNT; ++i)
        if (gpu->output_memory[i])
            destroy_block(gpu, gpu->output_memory[i]);
    const DkMemBlock blocks[] = {gpu->commands_memory, gpu->upload, gpu->readback, gpu->code,
                                 gpu->descriptors, gpu->color_memory, gpu->depth_memory};
    for (unsigned i = 0; i < COUNT(blocks); ++i)
        if (blocks[i])
            destroy_block(gpu, blocks[i]);
    if (gpu->device)
        dkDeviceDestroy(gpu->device);
    free(gpu);
    game->gpu = NULL;
}

static DkScissor scissor_region(const Game *game, const D3DRect *rect)
{
    const struct NativeGpu *gpu = game->gpu;
    const DkScissor *area = &gpu->target_area;
    bool main = gpu->target_color == &gpu->color;
    unsigned src_width = main ? game->back.width : area->width;
    unsigned src_height = main ? game->back.height : area->height;
    unsigned x0 = (unsigned)rect->left * area->width / src_width;
    unsigned y0 = (unsigned)rect->top * area->height / src_height;
    unsigned x1 = (unsigned)rect->right * area->width / src_width;
    unsigned y1 = (unsigned)rect->bottom * area->height / src_height;
    return (DkScissor){area->x + x0, area->y + y0, x1 - x0, y1 - y0};
}

void gpu_clear(Game *game, const D3DRect *rect, unsigned flags, uint32_t color, float depth, uint8_t stencil)
{
    struct NativeGpu *gpu = game->gpu;
    DkCmdBuf commands = gpu->commands;
    const DkScissor *area = &gpu->target_area;
    const DkScissor scissor = scissor_region(game, rect);
    if (!scissor.width || !scissor.height)
        return;
    gpu->recorded.valid = 0;
    bool partial = scissor.width != area->width || scissor.height != area->height;
    if (partial)
        dkCmdBufSetScissors(commands, 0, &scissor, 1);
    if (flags & D3D_CLEAR_COLOR) {
        if (gpu->target_color == &gpu->color) {
            gpu->main_clear_color = color;
            ++gpu->main_color_clears;
            ++game->stats.back_clears;
            game->stats.white_clears += (color & 0xffffffu) == 0xffffffu;
            game->stats.after_clear = 0;
        }
        float rgba[] = {(color >> 16 & 255) / 255.f, (color >> 8 & 255) / 255.f,
                        (color & 255) / 255.f, (color >> 24) / 255.f};
        dkCmdBufClearColor(commands, 0, DkColorMask_RGBA, rgba);
    }
    if (flags & (D3D_CLEAR_DEPTH | D3D_CLEAR_STENCIL))
        dkCmdBufClearDepthStencil(commands, flags & D3D_CLEAR_DEPTH, depth,
                                  flags & D3D_CLEAR_STENCIL ? 255 : 0, stencil);
    if (partial)
        dkCmdBufSetScissors(commands, 0, area, 1);
}

static void store_depth(Surface *surface, float *depth, size_t index, uint32_t value)
{
    if (surface->format == D3D_DEPTH24_STENCIL8) {
        // Maxwell stores Z24 in the high bits and S8 in the low bits.
        depth[index] = (value >> 8) * (1.f / 16777215.f);
        surface->stencil_samples[index] = value;
    } else {
        memcpy(depth + index, &value, sizeof value);
    }
}

static bool read_frame(Game *game)
{
    struct NativeGpu *gpu = game->gpu;
    if (gpu->main_depth_format == DkImageFormat_Z24S8 && !render_stencil_allocate(&game->depth))
        return false;
    unsigned bytes = gpu->scene_width * gpu->scene_height * 4;
    unsigned depth_offset = align_up(bytes, 256);
    gpu->readback = memory(gpu, depth_offset + bytes, upload_flags);
    if (!gpu->readback)
        return false;
    DkGpuAddr address = dkMemBlockGetGpuAddr(gpu->readback);
    DkImageRect rect = {gpu->scene_x, gpu->scene_y, 0, gpu->scene_width, gpu->scene_height, 1};
    DkImageView view;
    dkCmdBufBarrier(gpu->commands, DkBarrier_Full, 0);
    dkImageViewDefaults(&view, &gpu->color);
    const DkCopyBuf color = {.addr = address};
    dkCmdBufCopyImageToBuffer(gpu->commands, &view, &rect, &color, 0);
    dkImageViewDefaults(&view, &gpu->depth);
    const DkCopyBuf depth = {.addr = address + depth_offset};
    dkCmdBufCopyImageToBuffer(gpu->commands, &view, &rect, &depth, 0);
    dkCmdBufBarrier(gpu->commands, DkBarrier_Full, DkInvalidateFlags_L2Cache);
    if (!submit(gpu))
        return false;
    const uint8_t *data = dkMemBlockGetCpuAddr(gpu->readback);
    const uint32_t *colors = (const uint32_t *)data;
    const uint32_t *depths = (const uint32_t *)(data + depth_offset);
    unsigned step = game->raster_divisor ? game->raster_divisor : 1, stride = game->back.width;
    for (unsigned y = 0; y < game->frame_height; ++y) {
        unsigned src_y = (2 * y + 1) * gpu->scene_height / (2 * game->frame_height);
        for (unsigned x = 0; x < game->frame_width; ++x) {
            unsigned src_x = (2 * x + 1) * gpu->scene_width / (2 * game->frame_width);
            unsigned source = src_y * gpu->scene_width + src_x;
            game->pixels[y * game->frame_width + x] = colors[source];
            store_depth(&game->depth, game->depth_pixels, (y * stride + x) * step, depths[source]);
        }
    }
    return true;
}

static bool download(struct NativeGpu *gpu, const DkImage *image, unsigned width, unsigned height,
                     void *destination, Surface *packed_depth)
{
    if (!destination || (packed_depth && !render_stencil_allocate(packed_depth)))
        return false;
    size_t bytes = (size_t)width * height * 4;
    DkMemBlock storage = memory(gpu, bytes, upload_flags);
    if (!storage)
        return false;
    DkImageView view;
    dkImageViewDefaults(&view, image);
    const DkImageRect rect = {0, 0, 0, width, height, 1};
    const DkCopyBuf buffer = {.addr = dkMemBlockGetGpuAddr(storage)};
    dkCmdBufBarrier(gpu->commands, DkBarrier_Full, 0);
    dkCmdBufCopyImageToBuffer(gpu->commands, &view, &rect, &buffer, 0);
    dkCmdBufBarrier(gpu->commands, DkBarrier_Full, DkInvalidateFlags_L2Cache);
    bool copied = submit(gpu);
    if (copied) {
        const uint32_t *pixels = dkMemBlockGetCpuAddr(storage);
        if (packed_depth) {
            for (size_t i = 0; i < (size_t)width * height; ++i)
                store_depth(packed_depth, destination, i, pixels[i]);
        } else {
            memcpy(destination, pixels, bytes);
        }
    }
    destroy_block(gpu, storage);
    return copied;
}

bool gpu_present(Game *game)
{
    struct NativeGpu *gpu = game->gpu;
    if (dkQueueIsInErrorState(gpu->queue)) {
        fprintf(game->log, "deko3d: queue already failed before image acquire at Present #%u\n", game->presents);
        return false;
    }
    if (!gpu->swapchain && !create_output(gpu))
        return gpu_fallback(game, "could not create the 720p swapchain");
    uint64_t acquire = native_now_ns(), fence = 0;
    int slot = dkQueueAcquireImage(gpu->queue, gpu->swapchain);
    acquire = native_now_ns() - acquire;
    if (slot < 0 || slot >= FRAME_COUNT)
        return gpu_fallback(game, "could not acquire a 720p output image");

    DkImageView src, dst;
    dkImageViewDefaults(&src, &gpu->color);
    dkImageViewDefaults(&dst, &gpu->output[slot]);
    DkImageRect full = {0, 0, 0, HD_WIDTH, HD_HEIGHT, 1};
    dkCmdBufBarrier(gpu->commands, DkBarrier_Full, 0);
    dkCmdBufCopyImage(gpu->commands, &src, &full, &dst, &full, 0);
    if (time_frame(gpu)) {
        report_time(gpu, true);
        gpu->timing[gpu->arena].frame = game->presents;
    }
    if (!submit_commands(gpu)) {
        fprintf(game->log, "deko3d: could not submit Present #%u (%u draws, %u native vertex, %u upload bytes)\n",
                game->presents, gpu->submitted_draws, gpu->vertex_shader_draws, gpu->cursor);
        return false;
    }
    dkQueueSignalFence(gpu->queue, &gpu->frame_fences[gpu->arena], false);
    gpu->frame_pending[gpu->arena] = true;
    gpu->submitted[gpu->arena] = ++gpu->serial;
    dkQueuePresentImage(gpu->queue, gpu->swapchain, slot);
    if (dkQueueIsInErrorState(gpu->queue)) {
        fprintf(game->log, "deko3d: queue failed after present at Present #%u\n", game->presents);
        return false;
    }
    gpu->arena = (gpu->arena + 1) % FRAME_COUNT;
    if (gpu->frame_pending[gpu->arena]) {
        GpuTiming *sample = &gpu->timing[gpu->arena];
        uint64_t wait_started = native_now_ns();
        DkResult result = dkFenceWait(&gpu->frame_fences[gpu->arena], -1);
        if (result != DkResult_Success) {
            fprintf(game->log, "deko3d: fence wait failed at Present #%u with result %u\n",
                    game->presents, (unsigned)result);
            return false;
        }
        fence = native_now_ns() - wait_started;
        gpu->frame_pending[gpu->arena] = false;
        dkCmdBufClear(gpu->commands);
        reclaim(gpu, gpu->arena);
        if (gpu->submitted[gpu->arena] == 1 || game->sample_cpu || !(game->presents % 120))
            fprintf(game->log, "GPU completed #%u fence=%u arena=%u pendingRelease=%u reclaimed=%u "
                    "owned=%llu peak=%llu extraCommandPages=%u\n", game->presents,
                    gpu->submitted[gpu->arena], gpu->arena, gpu->retired, gpu->reclaimed,
                    (unsigned long long)gpu->allocated, (unsigned long long)gpu->high_water, gpu->extensions);
        if (sample->frame) {
            uint64_t wait_ns = fence;
            accumulate_gpu_time(gpu);
            if (sample->valid)
                fprintf(game->log, "GPU timing Present #%u: %.2f ms across %u command lists, %.2f ms CPU fence wait\n",
                        sample->frame, sample->ns / 1e6, sample->lists, wait_ns / 1e6);
            *sample = (GpuTiming){0};
        }
    }
    gpu->cursor = 0;
    if (game->sample_cpu || !(game->presents % 30))
        fprintf(game->log, "GPU flow #%u acquire=%.2f fence=%.2f idle=%.2f ms flush=%llu bytes draws=%u offscreen=%u\n",
                game->presents, acquire/1e6, fence/1e6, gpu->idle_ns/1e6,
                (unsigned long long)gpu->upload_flush_bytes, gpu->submitted_draws, gpu->offscreen_draws);
    game->gpu_wait_ns = acquire + fence + gpu->idle_ns;
    gpu->idle_ns = gpu->upload_flush_bytes = 0;
    ++gpu->frames;
    begin(gpu);
    if (gpu->frames == 1 || !(gpu->frames % 30))
        fprintf(game->log, "Live deko3d frame #%u: %u draws (%u with GPU vertex shading), 1280x720 swapchain, "
                "%u offscreen draws, %u synchronous submits, %u depth-tested backbuffer draws, %u backbuffer color clears (last %08x)\n",
                game->presents, gpu->submitted_draws, gpu->vertex_shader_draws,
                gpu->offscreen_draws, gpu->synchronous_submits, gpu->main_depth_draws,
                gpu->main_color_clears, gpu->main_clear_color);
    game->stats.drawn_after_clear += game->stats.after_clear;
    game->stats.after_clear = 0;
    gpu->submitted_draws = 0;
    gpu->vertex_shader_draws = 0;
    gpu->offscreen_draws = 0;
    gpu->main_depth_draws = 0;
    gpu->main_color_clears = 0;
    gpu->main_clear_color = 0;
    gpu->synchronous_submits = 0;
    return true;
}

unsigned gpu_output_width(const Game *game)
{
    return game->gpu ? HD_WIDTH : game->frame_width;
}

unsigned gpu_output_height(const Game *game)
{
    return game->gpu ? HD_HEIGHT : game->frame_height;
}

bool gpu_fallback(Game *game, const char *reason)
{
    struct NativeGpu *gpu = game->gpu;
    bool copied = read_frame(game);
    for (unsigned i = 0; copied && i < MAX_GPU_TEXTURES; ++i) {
        const GpuTexture *entry = &gpu->textures[i];
        if (entry->rendered)
            copied = download(gpu, &entry->image, entry->width, entry->height, entry->surface->decoded, NULL);
    }
    for (unsigned i = 0; copied && i < COUNT(gpu->offscreen_depth); ++i) {
        const GpuDepth *entry = &gpu->offscreen_depth[i];
        if (entry->rendered)
            copied = download(gpu, &entry->image, entry->width, entry->height, entry->surface->depth_samples,
                              entry->format == DkImageFormat_Z24S8 ? entry->surface : NULL);
    }
    fprintf(game->log, "Live deko3d switched to CPU at Present #%u: %s\n", game->presents, reason);
    gpu_close(game);
    game->gpu_requested = false;
    return copied;
}

static bool reserve(struct NativeGpu *gpu, unsigned bytes, unsigned *offset)
{
    *offset = align_up(gpu->cursor, 256);
    if (bytes > UPLOAD_BYTES)
        return false;
    if (*offset > UPLOAD_BYTES - bytes) {
        if (!submit(gpu))
            return false;
        *offset = 0;
    }
    gpu->cursor = *offset + bytes;
    *offset += gpu->arena * UPLOAD_BYTES;
    return true;
}

static DkImageFormat compressed_format(const Surface *surface)
{
    FreakOutTextureLayout layout;
    if ((surface->usage & 1) ||
        !freakout_dxt_layout(surface->format, surface->width, surface->height, 0, &layout) ||
        layout.premultiplied_alpha)
        return DkImageFormat_None;
    return layout.format;
}

bool gpu_uses_compressed_texture(const Surface *surface)
{
    return compressed_format(surface) != DkImageFormat_None;
}

static bool upload_texture_level(Game *game, GpuTexture *entry, const Surface *surface,
                                 unsigned level, bool compressed, bool fresh)
{
    struct NativeGpu *gpu = game->gpu;
    unsigned bytes = compressed ? surface_bytes(surface) : surface->width * surface->height * 4;
    uint32_t *decoded = !compressed && !surface->decoded ? decode_texture(game, surface) : NULL;
    const void *pixels = compressed ? (const void *)game_bytes(game, surface->data, bytes) :
                         surface->decoded ? surface->decoded : decoded;
    unsigned offset;
    bool ready = pixels && reserve(gpu, bytes, &offset);
    if (ready) {
        uint8_t *upload = dkMemBlockGetCpuAddr(gpu->upload);
        memcpy(upload + offset, pixels, bytes);
    }
    free(decoded);
    if (!ready)
        return false;

    DkImageView view;
    dkImageViewDefaults(&view, &entry->image);
    view.mipLevelOffset = level;
    view.mipLevelCount = 1;
    const DkCopyBuf buffer = {.addr = dkMemBlockGetGpuAddr(gpu->upload) + offset};
    const DkImageRect rect = {0, 0, 0, surface->width, surface->height, 1};
    if (!fresh)
        dkCmdBufBarrier(gpu->commands, DkBarrier_Full, 0);
    dkCmdBufCopyBufferToImage(gpu->commands, &buffer, &view, &rect, 0);
    gpu->recorded.valid = 0;
    game->stats.mip_copies += level != 0;
    entry->generations[level] = surface->gpu_generation;
    if (compressed)
        gpu->compressed_uploads += bytes;
    else
        gpu->rgba_uploads += bytes;
    gpu->mip_uploads += level != 0;
    return true;
}

static int texture(Game *game, const Surface *source, bool as_target)
{
    struct NativeGpu *gpu = game->gpu;
    DkImageFormat format = compressed_format(source);
    bool compressed = format != DkImageFormat_None;
    if (!compressed)
        format = DkImageFormat_RGBA8_Unorm;
    uintptr_t key = (uintptr_t)source >> 3;
    unsigned *cached = &gpu->texture_cache[(key ^ (key >> 10)) & (TEXTURE_CACHE_SIZE - 1)];
    unsigned i = *cached;
    if (!i || gpu->textures[--i].surface != source) {
        unsigned available = MAX_GPU_TEXTURES;
        for (i = 0; i < MAX_GPU_TEXTURES; ++i) {
            if (gpu->textures[i].surface == source)
                break;
            if (!gpu->textures[i].surface && !gpu->textures[i].retire_arena && available == MAX_GPU_TEXTURES)
                available = i;
        }
        if (i == MAX_GPU_TEXTURES)
            i = available;
    }
    if (i == MAX_GPU_TEXTURES && gpu->retired && submit(gpu)) {
        for (i = 0; i < MAX_GPU_TEXTURES && gpu->textures[i].surface; ++i) {}
    }
    if (i == MAX_GPU_TEXTURES)
        return -1;
    GpuTexture *entry = &gpu->textures[i];
    entry->last_frame = game->presents + 1;
    entry->id = source->trace_id;
    if (entry->surface == source && ((entry->rendered && entry->generations[0] == source->gpu_generation) ||
        (source->gpu_generation && entry->checked_generation == game->texture_generation))) {
        *cached = i + 1;
        return i;
    }
    if (!as_target && !source->gpu_generation)
        return -1;
    bool target = (source->usage & 1) != 0;
    unsigned levels = 1;
    while (!target && levels < source->mip_count && source[levels].gpu_generation)
        ++levels;
    if (entry->memory && (entry->target != target || entry->format != format ||
                          entry->width != source->width || entry->height != source->height ||
                          entry->levels != levels)) {
        if (!submit(gpu))
            return -1;
        destroy_block(gpu, entry->memory);
        entry->memory = NULL;
        memset(entry->generations, 0, sizeof entry->generations);
    }
    bool fresh = !entry->memory;
    if (fresh) {
        entry->memory = image_levels(gpu, &entry->image, source->width, source->height, levels, format,
                                     target ? DkImageFlags_UsageRender : 0);
        if (!entry->memory)
            return -1;
        entry->width = source->width;
        entry->height = source->height;
        entry->target = target;
        entry->format = format;
        entry->levels = levels;
        DkImageView view;
        dkImageViewDefaults(&view, &entry->image);
        DkImageDescriptor descriptor;
        dkImageDescriptorInitialize(&descriptor, &view, false, false);
        uint8_t *table = dkMemBlockGetCpuAddr(gpu->descriptors);
        memcpy(table + i * sizeof descriptor, &descriptor, sizeof descriptor);
    }
    entry->surface = source;
    bool changed = fresh;
    for (unsigned level = 0; level < levels; ++level) {
        uint32_t generation = source[level].gpu_generation;
        if (!generation || entry->generations[level] == generation)
            continue;
        if (!upload_texture_level(game, entry, &source[level], level, compressed, fresh))
            return -1;
        changed = true;
    }
    if (changed)
        dkCmdBufBarrier(gpu->commands, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
    entry->checked_generation = game->texture_generation;
    *cached = i + 1;
    return i;
}

static GpuDepth *depth_target(struct NativeGpu *gpu, Surface *surface)
{
    GpuDepth *entry = NULL;
    for (unsigned i = 0; i < COUNT(gpu->offscreen_depth); ++i) {
        GpuDepth *current = &gpu->offscreen_depth[i];
        if (current->surface == surface) {
            current->last_frame = gpu->owner->presents + 1;
            return current;
        }
        if (!entry && !current->surface && !current->retire_arena)
            entry = current;
    }
    if (!entry && gpu->retired && submit(gpu)) {
        for (unsigned i = 0; i < MAX_SURFACES; ++i)
            if (!gpu->offscreen_depth[i].surface) {
                entry = &gpu->offscreen_depth[i];
                break;
            }
    }
    if (!entry)
        return NULL;
    entry->id = surface->trace_id;
    entry->last_frame = gpu->owner->presents + 1;
    DkImageFormat format = depth_format(surface);
    if (entry->memory && (entry->format != format || entry->width != surface->width ||
                          entry->height != surface->height)) {
        if (!submit(gpu))
            return NULL;
        destroy_block(gpu, entry->memory);
        entry->memory = NULL;
    }
    if (!entry->memory) {
        entry->memory = image(gpu, &entry->image, surface->width, surface->height,
                              format, DkImageFlags_UsageRender);
        if (!entry->memory)
            return NULL;
        entry->format = format;
        entry->width = surface->width;
        entry->height = surface->height;
    }
    entry->surface = surface;
    return entry;
}

bool gpu_set_target(Game *game, Surface *color, Surface *depth)
{
    struct NativeGpu *gpu = game->gpu;
    bool primary = color == &game->back;
    if ((depth == &game->depth && !primary) || (depth && depth != &game->depth && primary))
        return false;
    if (!primary && depth && (color->width > depth->width || color->height > depth->height))
        return false;
    GpuTexture *color_entry = NULL;
    GpuDepth *depth_entry = NULL;
    if (!primary) {
        int index = texture(game, color, true);
        if (index < 0)
            return false;
        color_entry = &gpu->textures[index];
        if (depth && !(depth_entry = depth_target(gpu, depth)))
            return false;
    }
    const DkImage *color_image = primary ? &gpu->color : &color_entry->image;
    const DkImage *depth_image = depth ? (primary ? &gpu->depth : &depth_entry->image) : NULL;
    if (gpu->target_dirty || color_image != gpu->target_color || depth_image != gpu->target_depth) {
        dkCmdBufBarrier(gpu->commands, DkBarrier_Full, DkInvalidateFlags_Image);
        gpu->target_color = color_image;
        gpu->target_depth = depth_image;
        gpu->target_area = primary ? (DkScissor){gpu->scene_x, gpu->scene_y, gpu->scene_width, gpu->scene_height}
                                   : (DkScissor){0, 0, color->width, color->height};
        gpu->target_alpha = color->format == 21;
        bind_target(gpu);
    }
    if (color_entry && !color_entry->rendered) {
        if (!color_entry->generations[0]) {
            const float black[4] = {0, 0, 0, !gpu->target_alpha};
            dkCmdBufClearColor(gpu->commands, 0, DkColorMask_RGBA, black);
        }
        color_entry->rendered = true;
        fprintf(game->log, "Live deko3d offscreen target: %ux%u\n", color->width, color->height);
    }
    if (depth_entry && !depth_entry->rendered) {
        dkCmdBufClearDepthStencil(gpu->commands, true, 1.f, depth_entry->format == DkImageFormat_Z24S8 ? 255 : 0, 0);
        depth_entry->rendered = true;
    }
    return true;
}

void gpu_release_surface(Game *game, const Surface *surface)
{
    struct NativeGpu *gpu = game->gpu;
    bool bound = false;
    for (unsigned i = 0; i < MAX_GPU_TEXTURES; ++i) {
        GpuTexture *entry = &gpu->textures[i];
        if (entry->surface == surface) {
            // A fence for the current batch covers all earlier uses on this queue.
            entry->retire_arena = gpu->arena + 1;
            ++gpu->retired;
            if (surface->usage & 3)
                fprintf(game->log, "GPU retire #%u color id=%u last=%u slot=%u fence=%u bytes=%u\n",
                        game->presents + 1, entry->id, entry->last_frame, i, gpu->serial + 1,
                        entry->memory ? dkMemBlockGetSize(entry->memory) : 0);
            entry->surface = NULL;
            entry->checked_generation = 0;
            memset(entry->generations, 0, sizeof entry->generations);
            entry->rendered = false;
            bound = gpu->target_color == &entry->image;
            break;
        }
    }
    for (unsigned i = 0; i < COUNT(gpu->offscreen_depth); ++i) {
        GpuDepth *entry = &gpu->offscreen_depth[i];
        if (entry->surface == surface) {
            // A fence for the current batch covers all earlier uses on this queue.
            entry->retire_arena = gpu->arena + 1;
            ++gpu->retired;
            if (surface->usage & 3)
                fprintf(game->log, "GPU retire #%u depth id=%u last=%u slot=%u fence=%u bytes=%u\n",
                        game->presents + 1, entry->id, entry->last_frame, i, gpu->serial + 1,
                        entry->memory ? dkMemBlockGetSize(entry->memory) : 0);
            entry->surface = NULL;
            entry->rendered = false;
            bound |= gpu->target_depth == &entry->image;
            break;
        }
    }
    if (bound) {
        gpu->target_color = &gpu->color;
        gpu->target_depth = &gpu->depth;
        gpu->target_area = (DkScissor){gpu->scene_x, gpu->scene_y, gpu->scene_width, gpu->scene_height};
        gpu->target_alpha = false;
        gpu->target_dirty = true;
    }
}

static unsigned gpu_program(int source)
{
    unsigned key = (unsigned)source + 3u;
    unsigned index = key < COUNT(gpu_program_indices) ? gpu_program_indices[key] : 0;
    return index ? index - 1 : COUNT(gpu_programs);
}

static bool stage_indices(uint16_t *destination, const GpuGeometry *geometry, bool rebase)
{
    if (!rebase) {
        memcpy(destination, geometry->indices, geometry->index_count * sizeof *destination);
        return true;
    }
    const uint8_t *source = geometry->indices;
    for (unsigned i = 0; i < geometry->index_count; ++i, source += geometry->index_size) {
        uint32_t index = 0;
        memcpy(&index, source, geometry->index_size);
        if (index < geometry->minimum || index - geometry->minimum >= geometry->count)
            return false;
        destination[i] = index - geometry->minimum;
    }
    return true;
}

static DkBlendFactor blend_factor(unsigned factor, bool alpha)
{
    if (factor == 14)
        return alpha ? DkBlendFactor_ConstAlpha : DkBlendFactor_ConstColor;
    if (factor == 15)
        return alpha ? DkBlendFactor_InvConstAlpha : DkBlendFactor_InvConstColor;
    if (alpha && factor == 11)
        return DkBlendFactor_One;
    return factor;
}

static GpuGeometryUpload *geometry_slot(struct NativeGpu *gpu, const GpuGeometry *draw)
{
    if (!draw->vertex_revision || (draw->index_size && !draw->index_revision))
        return NULL;
    uintptr_t hash = ((uintptr_t)draw->vertices >> 4) ^ ((uintptr_t)draw->indices >> 5);
    hash ^= (hash >> 11) ^ draw->minimum;
    return &gpu->geometry[hash & (GEOMETRY_CACHE_SIZE - 1)];
}

static bool uploaded_geometry(const struct NativeGpu *gpu, const GpuGeometryUpload *entry,
                              const GpuGeometry *draw)
{
    return entry && entry->epoch == gpu->upload_epoch &&
           entry->vertices == draw->vertices && entry->indices == draw->indices &&
           entry->vertex_revision == draw->vertex_revision && entry->index_revision == draw->index_revision &&
           entry->count == draw->count && entry->stride == draw->stride && entry->index_count == draw->index_count &&
           entry->index_size == draw->index_size && entry->minimum == draw->minimum;
}

bool gpu_draw(Game *game, const GpuGeometry *geometry,
              const Surface *const textures[16], unsigned sampler_mask)
{
    if (!geometry->count)
        return true;
    struct NativeGpu *gpu = game->gpu;
    int source = game->pixel_shader ? program_source_index(game, game->pixel_shader) : -1;
    if (game->pixel_shader && source < 0)
        return false;
    unsigned fragment_program = gpu_program(source);
    bool native_vertex = geometry->vertex_constants != NULL;
    int vertex_source = native_vertex ? program_source_index(game, game->vertex_shader) : -3;
    if (native_vertex && vertex_source < 0)
        return false;
    unsigned vertex_program = gpu_program(vertex_source);
    if (fragment_program == COUNT(gpu_programs) || vertex_program == COUNT(gpu_programs) ||
        dkShaderGetStage(&gpu->programs[fragment_program]) != DkStage_Fragment ||
        dkShaderGetStage(&gpu->programs[vertex_program]) != DkStage_Vertex)
        return false;
    DkResHandle handles[16] = {0};
    for (unsigned slot = 0; slot < 16; ++slot) {
        if (!(sampler_mask & (1u << slot)))
            continue;
        unsigned u = game->samplers[slot][1], v = game->samplers[slot][2];
        if (u > 3 || v > 3 || !textures[slot])
            return false;
        int index = texture(game, textures[slot], false);
        if (index < 0 || &gpu->textures[index].image == gpu->target_color)
            return false;
        unsigned sampler = (u > 1 ? u - 1 : 0) + 3 * (v > 1 ? v - 1 : 0);
        const uint32_t *state = game->samplers[slot];
        sampler += 9 * (state[6] >= 2) + 18 * (state[5] >= 2);
        sampler += 36 * (state[7] <= 2 ? state[7] : 0);
        handles[slot] = dkMakeTextureHandle(index, sampler);
    }

    unsigned bytes = geometry->count * geometry->stride;
    unsigned index_bytes = geometry->index_size ? geometry->index_count * sizeof(uint16_t) : 0;
    unsigned index_offset = align_up(bytes, DK_UNIFORM_BUF_ALIGNMENT);
    unsigned geometry_size = align_up(index_offset + index_bytes, DK_UNIFORM_BUF_ALIGNMENT);
    unsigned pixel_size = game->pixel_shader ? sizeof game->pixel_constants : sizeof(FixedCombiner);
    const void *pixel_uniforms = game->pixel_shader ? (const void *)game->pixel_constants : geometry->combiner;
    if (!pixel_uniforms)
        return false;
    unsigned vertex_offset = align_up(pixel_size, DK_UNIFORM_BUF_ALIGNMENT);
    typedef struct {
        ShaderVec registers[256];
        uint32_t flags[4];
    } VertexUniforms;
    unsigned uniform_bytes = align_up(sizeof(VertexUniforms), DK_UNIFORM_BUF_ALIGNMENT);
    unsigned constants_size = vertex_offset + (native_vertex ? uniform_bytes : 0);

    GpuGeometryUpload *slot = native_vertex ? geometry_slot(gpu, geometry) : NULL;
    bool reuse = uploaded_geometry(gpu, slot, geometry) &&
                 align_up(gpu->cursor, DK_UNIFORM_BUF_ALIGNMENT) <= UPLOAD_BYTES - constants_size;
    unsigned offset;
    if (!reserve(gpu, (reuse ? 0 : geometry_size) + constants_size, &offset))
        return false;
    unsigned stream_offset = reuse ? slot->offset : offset;
    unsigned constants_offset = reuse ? offset : offset + geometry_size;
    uint8_t *upload = dkMemBlockGetCpuAddr(gpu->upload);
    if (!reuse) {
        if (index_bytes && !stage_indices((uint16_t *)(upload + offset + index_offset), geometry, native_vertex))
            return false;
        memcpy(upload + offset, geometry->vertices, bytes);
        if (slot) {
            *slot = (GpuGeometryUpload){
                .vertices = geometry->vertices, .indices = geometry->indices,
                .vertex_revision = geometry->vertex_revision, .index_revision = geometry->index_revision,
                .count = geometry->count, .stride = geometry->stride, .index_count = geometry->index_count,
                .index_size = geometry->index_size, .minimum = geometry->minimum,
                .epoch = gpu->upload_epoch, .offset = offset,
            };
        }
    }
    memcpy(upload + constants_offset, pixel_uniforms, pixel_size);
    if (native_vertex) {
        VertexUniforms *uniforms = (VertexUniforms *)(upload + constants_offset + vertex_offset);
        memcpy(uniforms->registers, geometry->vertex_constants, sizeof uniforms->registers);
        uniforms->flags[0] = geometry->software_skin;
        uniforms->flags[1] = uniforms->flags[2] = uniforms->flags[3] = 0;
    }
    DkGpuAddr upload_address = dkMemBlockGetGpuAddr(gpu->upload);
    DkGpuAddr address = upload_address + stream_offset;
    DkCmdBuf commands = gpu->commands;
    const DkShader *programs[] = {&gpu->programs[vertex_program], &gpu->programs[fragment_program]};
    RecordedState *last = &gpu->recorded;
    const unsigned pair[2] = {vertex_program, fragment_program};
    if (command_changed(&last->valid, FO_PROGRAMS, last->pair, pair, sizeof pair)) {
        dkCmdBufBindShaders(commands, DkStageFlag_GraphicsMask, programs, 2);
        ++game->stats.shader_binds;
    } else {
        ++game->stats.shader_reuses;
    }
    // Buffer addresses and texture contents may change even for identical shaders.
    // Always emit the resource bindings and all dynamic values.
    dkCmdBufBindUniformBuffer(commands, DkStage_Fragment, 0, upload_address + constants_offset,
                             align_up(pixel_size, DK_UNIFORM_BUF_ALIGNMENT));
    if (native_vertex)
        dkCmdBufBindUniformBuffer(commands, DkStage_Vertex, 0, upload_address + constants_offset + vertex_offset, uniform_bytes);
    if (sampler_mask)
        dkCmdBufBindTextures(commands, DkStage_Fragment, 0, handles, 32u - __builtin_clz(sampler_mask));
    DkVtxAttribState attributes[16];
    unsigned attribute_count = native_vertex ? COUNT(attributes) : SHADER_VARYINGS + 1;
    static const DkVtxAttribSize attribute_sizes[] = {
        DkVtxAttribSize_1x32, DkVtxAttribSize_2x32, DkVtxAttribSize_3x32, DkVtxAttribSize_4x32, DkVtxAttribSize_4x8,
    };
    for (unsigned i = 0; i < attribute_count; ++i) {
        if (native_vertex && !geometry->attributes[i].present) {
            attributes[i] = (DkVtxAttribState){
                .isFixed = true, .size = DkVtxAttribSize_1x32, .type = DkVtxAttribType_Float,
            };
            continue;
        }
        bool color = native_vertex && geometry->attributes[i].type == 4;
        attributes[i] = (DkVtxAttribState){
            .offset = native_vertex ? geometry->attributes[i].offset : i * 16,
            .size = native_vertex ? attribute_sizes[geometry->attributes[i].type] : DkVtxAttribSize_4x32,
            .type = color ? DkVtxAttribType_Unorm : DkVtxAttribType_Float, .isBgra = color,
        };
    }
    const DkVtxBufferState buffer = {.stride = geometry->stride};
    size_t layout_bytes = attribute_count * sizeof attributes[0];
    if (!(last->valid & FO_LAYOUT) || last->stride != geometry->stride ||
        last->attribute_count != attribute_count || memcmp(last->attributes, attributes, layout_bytes)) {
        dkCmdBufBindVtxAttribState(commands, attributes, attribute_count);
        dkCmdBufBindVtxBufferState(commands, &buffer, 1);
        last->valid |= FO_LAYOUT;
        last->stride = geometry->stride;
        last->attribute_count = attribute_count;
        memcpy(last->attributes, attributes, layout_bytes);
        ++game->stats.state_binds;
    } else {
        ++game->stats.state_reuses;
    }
    dkCmdBufBindVtxBuffer(commands, 0, address, bytes);

    bool main_target = gpu->target_color == &gpu->color;
    float sx = main_target ? (float)gpu->scene_width / game->back.width : 1.f;
    float sy = main_target ? (float)gpu->scene_height / game->back.height : 1.f;
    float near, far;
    memcpy(&near, &game->viewport[4], sizeof near);
    memcpy(&far, &game->viewport[5], sizeof far);
    const DkViewport viewport = {gpu->target_area.x + game->viewport[0] * sx,
                                 gpu->target_area.y + game->viewport[1] * sy,
                                 game->viewport[2] * sx, game->viewport[3] * sy, near, far};
    if (command_changed(&last->valid, FO_VIEWPORT, &last->viewport, &viewport, sizeof viewport)) {
        dkCmdBufSetViewports(commands, 0, &viewport, 1);
        ++game->stats.state_binds;
    } else {
        ++game->stats.state_reuses;
    }
    DkRasterizerState rasterizer = {0};
    dkRasterizerStateDefaults(&rasterizer);
    rasterizer.cullMode = game->raster[22] <= 1 ? DkFace_None : DkFace_Back;
    rasterizer.frontFace = game->raster[22] == 3 ? DkFrontFace_CW : DkFrontFace_CCW;
    if (command_changed(&last->valid, FO_RASTER, &last->raster, &rasterizer, sizeof rasterizer)) {
        dkCmdBufBindRasterizerState(commands, &rasterizer);
        ++game->stats.state_binds;
    } else {
        ++game->stats.state_reuses;
    }
    DkDepthStencilState depth = {0};
    dkDepthStencilStateDefaults(&depth);
    depth.depthTestEnable = game->raster[7] != 0;
    depth.depthWriteEnable = depth.depthTestEnable && game->raster[14];
    depth.depthCompareOp = depth.depthTestEnable ? game->raster[23] : DkCompareOp_Always;
    depth.stencilTestEnable = game->raster[D3D_STENCIL_ENABLE] != 0;
    if (depth.stencilTestEnable) {
        const uint32_t *state = game->raster;
        bool two_sided = state[D3D_TWO_SIDED_STENCIL] != 0;
        bool ccw_front = rasterizer.frontFace == DkFrontFace_CCW;
        unsigned front = two_sided && ccw_front ? D3D_CCW_STENCIL_FAIL : D3D_STENCIL_FAIL;
        unsigned back = two_sided && !ccw_front ? D3D_CCW_STENCIL_FAIL : D3D_STENCIL_FAIL;
        depth.stencilFrontFailOp = state[front];
        depth.stencilFrontDepthFailOp = state[front + 1];
        depth.stencilFrontPassOp = state[front + 2];
        depth.stencilFrontCompareOp = state[front + 3];
        depth.stencilBackFailOp = state[back];
        depth.stencilBackDepthFailOp = state[back + 1];
        depth.stencilBackPassOp = state[back + 2];
        depth.stencilBackCompareOp = state[back + 3];
        dkCmdBufSetStencil(commands, DkFace_FrontAndBack, state[D3D_STENCIL_WRITE_MASK],
                           state[D3D_STENCIL_REF], state[D3D_STENCIL_MASK]);
    }
    if (command_changed(&last->valid, FO_DEPTH, &last->depth, &depth, sizeof depth)) {
        dkCmdBufBindDepthStencilState(commands, &depth);
        ++game->stats.state_binds;
    } else {
        ++game->stats.state_reuses;
    }
    DkColorState color = {0};
    dkColorStateDefaults(&color);
    dkColorStateSetBlendEnable(&color, 0, game->raster[27] != 0);
    if (game->raster[15] && game->raster[25] >= 1 && game->raster[25] <= 8) {
        color.alphaCompareOp = game->raster[25];
        dkCmdBufSetAlphaRef(commands, (game->raster[24] & 255) / 255.f);
    }
    if (command_changed(&last->valid, FO_COLOR, &last->color, &color, sizeof color)) {
        dkCmdBufBindColorState(commands, &color);
        ++game->stats.state_binds;
    } else {
        ++game->stats.state_reuses;
    }
    if (game->raster[27]) {
        DkBlendState blend = {0};
        dkBlendStateDefaults(&blend);
        bool separate = game->raster[D3D_SEPARATE_ALPHA_BLEND];
        unsigned src = game->raster[19], dst = game->raster[20];
        unsigned src_alpha = separate ? game->raster[D3D_SRC_BLEND_ALPHA] : src;
        unsigned dst_alpha = separate ? game->raster[D3D_DST_BLEND_ALPHA] : dst;
        unsigned operation = game->raster[D3D_BLEND_OP];
        if (!gpu->target_alpha && (src == 7 || src == 8 || dst == 7 || dst == 8))
            ++game->stats.alpha_factors;
        dkBlendStateSetOps(&blend, operation, separate ? game->raster[D3D_BLEND_OP_ALPHA] : operation);
        dkBlendStateSetFactors(&blend, blend_factor(src, false), blend_factor(dst, false),
                               blend_factor(src_alpha, true), blend_factor(dst_alpha, true));
        if (src >= 14 || dst >= 14 || src_alpha >= 14 || dst_alpha >= 14) {
            uint32_t color = game->raster[D3D_BLEND_FACTOR];
            dkCmdBufSetBlendConst(commands, (color >> 16 & 255) / 255.f, (color >> 8 & 255) / 255.f,
                                 (color & 255) / 255.f, (color >> 24) / 255.f);
        }
        if (command_changed(&last->valid, FO_BLEND, &last->blend, &blend, sizeof blend)) {
            dkCmdBufBindBlendState(commands, 0, &blend);
            ++game->stats.state_binds;
        } else {
            ++game->stats.state_reuses;
        }
    }
    DkColorWriteState mask = {0};
    dkColorWriteStateDefaults(&mask);
    unsigned channels = gpu->target_alpha ? DkColorMask_RGBA : DkColorMask_RGB;
    dkColorWriteStateSetMask(&mask, 0, game->raster[D3D_COLOR_WRITE_ENABLE] & channels);
    if (command_changed(&last->valid, FO_MASK, &last->mask, &mask, sizeof mask)) {
        dkCmdBufBindColorWriteState(commands, &mask);
        ++game->stats.state_binds;
    } else {
        ++game->stats.state_reuses;
    }
    bool scissored = game->raster[D3D_SCISSOR_TEST] != 0;
    if (scissored) {
        const DkScissor scissor = scissor_region(game, &game->scissor);
        if (!scissor.width || !scissor.height) {
            ++game->stats.scissor_empty;
            return true;
        }
        dkCmdBufSetScissors(commands, 0, &scissor, 1);
    }
    if (index_bytes) {
        dkCmdBufBindIdxBuffer(commands, DkIdxFormat_Uint16, address + index_offset);
        dkCmdBufDrawIndexed(commands, geometry->primitive, geometry->index_count, 1, 0, 0, 0);
    } else {
        dkCmdBufDraw(commands, geometry->primitive, geometry->count, 1, 0, 0);
    }
    if (scissored)
        dkCmdBufSetScissors(commands, 0, &gpu->target_area, 1);
    if (native_vertex) {
        ++gpu->vertex_shader_draws;
#ifdef FO_STEAM_GPU_TEST
        if (!gpu->vertex_program_seen[vertex_program]) {
            gpu->vertex_program_seen[vertex_program] = true;
            fprintf(game->log, "deko3d vertex %s with %s at Present #%u, %u vertices, %u indices, stride %u, skin %u\n",
                    gpu_programs[vertex_program].name, gpu_programs[fragment_program].name, game->presents,
                    geometry->count, index_bytes ? geometry->index_count : 0, geometry->stride, geometry->software_skin);
            fflush(game->log);
        }
#endif
    }
    if (native_vertex) {
        game->stats.geometry_hits += reuse;
        game->stats.geometry_misses += !reuse;
    }
    if (reuse)
        gpu->reused_geometry_bytes += bytes + index_bytes;
    else
        gpu->geometry_bytes += bytes + index_bytes;
    unsigned expanded = geometry->primitive == DkPrimitive_Triangles ? geometry->index_count :
                        (geometry->index_count - 2) * 3;
    gpu->expanded_bytes += expanded * sizeof(GpuVertex);
    if (main_target)
        ++game->stats.after_clear;
    ++gpu->submitted_draws;
    gpu->offscreen_draws += !main_target;
    gpu->main_depth_draws += main_target && depth.depthTestEnable;
    return true;
}
#endif
