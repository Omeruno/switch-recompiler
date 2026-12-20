#ifndef FREAKOUT_NATIVE_GAME_H
#define FREAKOUT_NATIVE_GAME_H
#include <stdbool.h>
#include <stdio.h>
#include "cpu.h"
#include "freakout_messages.h"
#include "freakout_pad.h"

enum {
    LOW_SIZE = FO_GUEST_MEMORY, RUNTIME_BASE = 0x7c340000, RUNTIME_SIZE = 0xe0000,
    API_BASE = 0x100000, CTOR_GATE = 0xff000, WINDOW_RETURN = 0xff010, THREAD_RETURN = 0xff020,
    AUDIO_RETURN = 0xff030, INPUT_ENUM_RETURN = 0xff040,
    PE_BASE = 0x400000,
    STACK = 0xbe0000, BSS = 0xa00000, COMMAND = BSS + 0x100, ARGV = BSS + 0x180,
    CRT_IOB = BSS + 0x900, CRT_FILE_SIZE = 32,
    HEAP_START = 0x01000000, RESOURCE_HEAP_START = 0x07000000, MAX_IMPORTS = 4096, MAX_SPANS = 131072,
    MAX_FILES = 64, MAX_SEARCHES = 8, MAX_LOCKS = 96, LOCK_CACHE_SIZE = 64, MAX_SEMAPHORES = 16, MAX_CTORS = 12, MAX_TEXTURES = 512, TEXTURE_BUCKETS = 2048, MAX_MIPS = 13,
    MAX_THREADS = 8, MAX_EVENTS = 32, MAX_BUFFERS = 8192, BUFFER_CACHE_SIZE = 4096, MAX_WAIT = 64, MAX_PROGRAMS = 256, PROGRAM_CACHE_SIZE = 512, MAX_SURFACES = 32,
};

typedef struct { const char *dll, *name; } Import;
typedef struct { const char *dll; const char *const *names; size_t count; } Methods;
typedef struct { uint32_t slot, target; } ImportBinding;
typedef struct { const char *name; uint32_t base, size; uint8_t sha256[32]; } Module;
typedef enum { SPAN_FREE, SPAN_GUEST, SPAN_RESOURCE } SpanKind;
typedef struct { uint32_t start, size; SpanKind kind; } Span;
typedef struct {
    size_t span_count, free_span_count;
    Span spans[MAX_SPANS];
    struct { uint32_t start, size; } free_spans[MAX_SPANS];
    uint32_t top, limit, allocations;
} Heap;
typedef struct { uint32_t next, end, stack, ret; } Constructors;
typedef struct {
    uint32_t format, usage, pool, width, height, data, refs;
    bool locked, read_only;
    uint8_t mip_count;
    uint32_t *decoded;
    float *depth_samples;
    uint8_t *stencil_samples;
    uint32_t gpu_generation, trace_id;
} Surface;
typedef struct {
    uint32_t handle, refs, levels, trace_id;
    uint32_t surfaces[MAX_MIPS];
    Surface mip[MAX_MIPS];
} Texture;

typedef struct { uint32_t proc, owner; bool destroying; } GuestWindow;
typedef struct { uint32_t stack, ret, pop, proc, hwnd, stage; } WindowCall;
typedef struct {
    CPU cpu;
    uint32_t seh, crt, last_error, stack_base, error_message;
    uint32_t wait[MAX_WAIT];
    unsigned wait_count;
    bool wait_all;
    uint64_t deadline;
    bool sleeping, suspended, exited, open;
    FreakOutMessageQueue messages;
    WindowCall callbacks[8];
    unsigned depth;
    bool quit_pending;
    uint32_t quit_code;
} GuestThread;

typedef struct {
    uint32_t handle, refs, bytes, data, usage, format, pool, kind, lock_start, lock_size;
    uint64_t revision;
    uint32_t trace_id, lock_flags;
    uint16_t next_slot;
    bool locked;
} Buffer;
typedef struct {
    uint32_t handle, refs, bytes, data, kind;
    int source_index;
    uint8_t digest[32];
    struct Shader *shader;
    uint32_t trace_id;
} Program;
typedef struct { int32_t left, top, right, bottom; } D3DRect;
enum {
    D3D_CLEAR_COLOR = 1, D3D_CLEAR_DEPTH = 2, D3D_CLEAR_STENCIL = 4,
    D3D_STENCIL_ENABLE = 52, D3D_STENCIL_FAIL = 53, D3D_STENCIL_ZFAIL = 54,
    D3D_STENCIL_PASS = 55, D3D_STENCIL_FUNC = 56, D3D_STENCIL_REF = 57,
    D3D_STENCIL_MASK = 58, D3D_STENCIL_WRITE_MASK = 59,
    D3D_SCISSOR_TEST = 174, D3D_TWO_SIDED_STENCIL = 185, D3D_CCW_STENCIL_FAIL = 186, D3D_CCW_STENCIL_ZFAIL = 187,
    D3D_CCW_STENCIL_PASS = 188, D3D_CCW_STENCIL_FUNC = 189,
    D3D_DEPTH24_STENCIL8 = 75,
    D3D_LIGHTING = 137, D3D_AMBIENT = 139, D3D_COLOR_VERTEX = 141,
    D3D_DIFFUSE_MATERIAL_SOURCE = 145, D3D_AMBIENT_MATERIAL_SOURCE = 147,
    D3D_EMISSIVE_MATERIAL_SOURCE = 148,
    D3D_COLOR_WRITE_ENABLE = 168, D3D_BLEND_OP = 171, D3D_BLEND_FACTOR = 193,
    D3D_SEPARATE_ALPHA_BLEND = 206, D3D_SRC_BLEND_ALPHA = 207,
    D3D_DST_BLEND_ALPHA = 208, D3D_BLEND_OP_ALPHA = 209,
};

typedef struct {
    uint8_t *low, *runtime;
    CPU cpu;
    const char *assets;
    FILE *log;
    const char *stop;
    uint32_t recent[8];
    unsigned recent_count;
    unsigned calls, presents, clears, clear_features, draws, frame_draws, presented_draws, program_draws;
    uint64_t render_ns;
    uint64_t sampled_guest_ns, sampled_import_ns;
    uint64_t gpu_wait_ns;
    uint32_t pad_last;
    struct {
        unsigned reads, down, up, held, vb, ib, readonly, discard, nooverwrite, rejects;
        uint64_t written;
        unsigned direct_calls, sampler_sets, bias_sets, bias_changes, level_sets, level_changes;
        unsigned shader_binds, shader_reuses, state_binds, state_reuses, target_binds;
        unsigned scissor_empty, no_triangles, bad_xyz, bad_rhw, bad_uv, bad_transform[3];
        unsigned first_bad_frame, first_bad_pc, first_bad_matrix, first_bad_lane, first_bad_word;
        unsigned back_clears, white_clears, after_clear, drawn_after_clear;
        unsigned skin_stride, skin_no_hook, skin_shader, skin_no_renderer, skin_invalid[3], skin_ok;
        unsigned mip_copies, alpha_factors, geometry_hits, geometry_misses;
    } stats;
    bool sample_cpu, skip_call_trace;
#ifdef FO_STEAM_GPU_TEST
    unsigned api_counts[MAX_IMPORTS];
    unsigned resource_frees;
    struct { unsigned frame, id, handle, kind; } retired[32];
#endif
    unsigned state_changes, next_resource, trace_skin, trace_switches, trace_waits;
    uint64_t draw_setup_ns;
    struct RenderScratch *render_scratch;
    unsigned frame_width, frame_height, raster_divisor;
    struct NativeGpu *gpu;
    uint32_t texture_generation;
    bool gpu_requested, gpu_vertex_programs;
    unsigned current_thread, thread_count, import_slice;
    uint64_t clock;
    GuestThread threads[MAX_THREADS];
    struct { bool open, manual, signaled; } events[MAX_EVENTS];
    uint64_t file_bytes;
    bool winmain;
    Import imports[MAX_IMPORTS];
    uint8_t import_handlers[MAX_IMPORTS], device_ops[MAX_IMPORTS];
    size_t import_count;
    struct { const Methods *methods; uint32_t address; } vtables[32];
    size_t vtable_count;
    Heap heap, resources;
    Constructors ctors[MAX_CTORS];
    unsigned ctor_count;
    FILE *files[MAX_FILES];
    FILE *asset_handles[MAX_FILES];
    void *file_memory[MAX_FILES];
    char *pending_save[MAX_FILES], *save_path[MAX_FILES];
    bool archive_file[MAX_FILES];
    unsigned archive_reads, uploads;
    bool resource_spill_reported, realtime_guest_clock, prefer_720p;
    uint64_t guest_clock_start_ns;
    struct Search *searches[MAX_SEARCHES];
    unsigned sound_driver, sound_output, sound_error;
    uint32_t distance_factor, audio_rate, audio_channels;
    bool audio_open, audio_dirty;
    struct AudioMixer *audio_mixer;
    uint32_t audio_serial, audio_seek;
    bool audio_callback_active;
    CPU audio_callback_cpu;
    unsigned audio_listener;
    struct { float position[3], velocity[3], forward[3], up[3]; } listeners[8];
    struct AudioBank *banks;
    unsigned audio_payload_bytes, audio_peak_bytes;
    struct AudioVoice {
        uint32_t source, sample, duration, start, frequency, mode, volume, pan;
        uint32_t serial, seek_id, seek_frame, priority;
        float distance[2], position[3], velocity[3];
        bool paused, spatial, notified;
    } voices[64];
    uint32_t video_objects[5], video_refs[5], notify_window, notify_message, notify_arg, notify_flags;
    bool video_unavailable, video_complete, video_visible, video_foreground;
    double video_position_value;
    GuestWindow windows[32];
    unsigned idle_polls;
    bool process_exited;
    uint32_t exit_code;
    struct { uint32_t address, depth; unsigned owner; } locks[MAX_LOCKS];
    uint8_t lock_cache[LOCK_CACHE_SIZE];
    struct { uint32_t count, max; } semaphores[MAX_SEMAPHORES];
    uint32_t random, cursor_count, window_count, window_proc;
    uint32_t d3d, d3d_refs, device, device_refs, backbuffer, depth_buffer;
    uint32_t color_target, depth_target;
    Surface back, depth;
    struct { uint32_t handle; Surface image; } surfaces[MAX_SURFACES];
    Texture textures[MAX_TEXTURES];
    uint16_t texture_heads[TEXTURE_BUCKETS], texture_links[MAX_TEXTURES * (MAX_MIPS + 1)];
    Buffer buffers[MAX_BUFFERS];
    uint16_t buffer_cache[BUFFER_CACHE_SIZE], free_buffer, buffer_top;
    uint64_t buffer_revision;
    Program programs[MAX_PROGRAMS];
    uint16_t program_cache[PROGRAM_CACHE_SIZE];
    uint32_t declaration, vertex_shader, pixel_shader;
    uint32_t vertex_constants[256][4], pixel_constants[32][4];
    unsigned deformed_frame, deformed_count, software_skin_draw, software_skin_updates, software_skin_deforms;
    uint32_t deformed_skins[64], skin_renderer;
    float software_skin_constants[7][4];
    float pose_position[3], pose_axes[3][3];
    float pose_axis_cos[3], pose_guest_delta;
    unsigned pose_frame;
    FoXboxPad pose_pad;
    D3DRect scissor;
    uint32_t clear, raster[256], samplers[16][16], stages[8][64], transforms[257][16], viewport[6];
    uint32_t stream, stream_offset, stride, indices, fvf, texture_slots[16];
    uint32_t material[17];
    struct { uint32_t index, values[26]; bool defined, enabled; } lights[64];
    bool scene;
    uint32_t *pixels;
    float *depth_pixels;
    uint32_t input, input_refs, keyboard, mouse, key_size, mouse_size;
    bool key_acquired, mouse_acquired;
    uint32_t controller, controller_refs, controller_size;
    bool controller_enabled, controller_acquired;
    FoXboxPad controller_state;
    struct {
        CPU caller;
        uint32_t callback, context, data, stride, count, index, pop;
    } input_enum;
    struct { int32_t minimum, maximum; uint32_t dead_zone; bool has_range; } controller_axes[5];
    uint8_t keys[256], virtual_keys[256];
} Game;

// Only track destroyed handles here. A handle can legally be reused later.
static inline void resource_retired(Game *g, uint32_t id, uint32_t h, unsigned kind)
{
#ifdef FO_STEAM_GPU_TEST
    unsigned i = g->resource_frees++ % 32;
    g->retired[i].frame = g->presents + 1;
    g->retired[i].id = id;
    g->retired[i].handle = h;
    g->retired[i].kind = kind;
#else
    (void)g; (void)id; (void)h; (void)kind;
#endif
}

extern const Methods d3d_root, d3d_device, d3d_surface, d3d_texture, di_root, di_device, video_graph, video_events, video_control, video_position, video_window;
extern const Methods d3d_vertex_buffer, d3d_index_buffer;
uint32_t advance(uint8_t *guest, uint8_t *runtime, CPU *cpu);
int has_block(uint32_t address);
void hash_bytes(const void *data, size_t size, uint8_t digest[32]);
void log_hash(FILE *log, const void *data, size_t size);
uint8_t *game_bytes(Game *game, uint32_t address, size_t length);
uint32_t allocate(Game *game, uint32_t size);
uint32_t reallocate(Game *g, uint32_t address, uint32_t size);
uint32_t resource_allocate(Game *g, uint32_t size);
bool release(Game *game, uint32_t address);
bool guest_release(Game *game, uint32_t address);
uint32_t arg(Game *game, unsigned index);
bool result(Game *game, uint32_t eax, unsigned pop);
uint32_t add_import(Game *game, const char *dll, const char *name);
uint32_t make_interface(Game *game, const Methods *methods);
bool asset_path(const Game *game, const char *name, char path[1024]);
FILE *open_asset(const Game *game, const char *name);
FILE *open_level_script(Game *g, const char *name, bool text, void **memory);
bool game_init(Game *game, const char *assets, FILE *log);
uint64_t native_now_ns(void);
bool game_step(Game *game);
void game_close(Game *game);
bool switch_thread(Game *g);
uint32_t thread_crt(Game *g);
bool thread_dispatch(Game *g, const Import *call);
bool render_allocate(Game *g);
bool render_clear(Game *g, unsigned flags, uint32_t color, float depth, uint32_t stencil,
                  const uint8_t *rects, unsigned count);
unsigned d3d_stencil_mask(const Surface *surface);
bool render_stencil_allocate(Surface *surface);
Surface *d3d_surface_lookup(Game *g, uint32_t handle, Texture **owner);
uint32_t surface_pitch(const Surface *s);
uint32_t surface_bytes(const Surface *s);
uint32_t *decode_texture(Game *g, const Surface *s);
bool d3dx_load_surface(Game *g);
void game_keys(Game *g, const uint8_t keys[256]);
bool input_enum_return(Game *g);
bool audio_bank_dispatch(Game *g, const Import *call);
void audio_bank_close(Game *g);
bool audio_output_open(Game *g);
void audio_output_close(Game *g);
void audio_frame(Game *g);
bool audio_update(Game *g);
bool render_geometry(Game *g, const Buffer *vb, const Buffer *ib);
void render_close(Game *g);
void skin_observe(Game *g);
bool skin_constants(Game *g, void *constants, uint32_t vertex_shader);
bool window_return(Game *g);
bool window_post(Game *g, FreakOutMessage msg);
bool win32_dispatch(Game *game, const Import *call);
bool d3d_dispatch(Game *game, const Import *call);
uint8_t device_operation(const char *name);
bool device_direct(Game *g, uint8_t op);
bool program_dispatch(Game *g, const Import *call);
const void *program_data(Game *g, uint32_t handle, size_t *bytes);
const struct Shader *program_shader(Game *g, uint32_t handle, bool vertex);
int program_source_index(Game *g, uint32_t handle);
bool program_matches(Game *game, uint32_t handle, size_t bytes, const uint8_t digest[32]);
void program_clear_declaration(Game *g);
bool d3dx_math_dispatch(Game *g, const char *name);
bool d3dx_image_dispatch(Game *g, const char *name);
Texture *d3d_texture_create(Game *g, uint32_t width, uint32_t height, uint32_t levels,
                            uint32_t usage, uint32_t format, uint32_t pool);
uint32_t d3d_texture_release(Game *g, Texture *texture);
bool input_dispatch(Game *game, const Import *call);
bool crt_dispatch(Game *game, const Import *call);
bool file_dispatch(Game *game, const Import *call);
void file_close_all(Game *game);
bool file_close_handle(Game *game, uint32_t handle);
bool media_dispatch(Game *game, const Import *call);
void media_close(Game *game);
#endif
