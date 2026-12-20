#include "game.h"
#include "trace.h"
#include "budget.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __SWITCH__
#include <switch.h>
#include "session_log.h"
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>
#include "freakout_pad_nx.h"
#include "gpu.h"
#endif

typedef bool (*FrameHandler)(Game *, void *);

static int compare_frame_times(const void *left, const void *right)
{
    uint64_t a = *(const uint64_t *)left, b = *(const uint64_t *)right;
    return (a > b) - (a < b);
}

uint64_t native_now_ns(void)
{
#ifdef __SWITCH__
    return armTicksToNs(armGetSystemTick());
#else
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000u + now.tv_nsec;
#endif
}

static bool run(Game *g, const char *assets, FILE *log, unsigned limit,
                FrameHandler on_frame, FrameHandler poll, void *data, unsigned raster_divisor, bool use_gpu)
{
    if (!game_init(g, assets, log))
        return false;
    g->raster_divisor = raster_divisor;
    g->gpu_requested = use_gpu;
    unsigned progress = 0;
    uint64_t sample_start = native_now_ns(), sample_render = 0, last_frame = sample_start;
    g->guest_clock_start_ns = sample_start;
    fprintf(log, "Win32 elapsed time: %s\n", g->realtime_guest_clock ? "monotonic clock" : "fixed per Present");
    uint64_t audio_ns = 0, presentation_ns = 0, input_ns = 0;
    uint64_t frame_ns[30];
    unsigned over_budget = 0, sample_calls = 0;
    unsigned posed_min = UINT32_MAX, posed_max = 0;
    unsigned deformed_min = UINT32_MAX, deformed_max = 0;
    bool seen_skinning = false;
#ifdef FO_STEAM_GPU_TEST
    unsigned last_pose_sample = 0;
    fo_trace_active = 0;
    budget_begin(g);
    fprintf(log, "Profile: %s, guest resolution from %s\n",
            g->skip_call_trace ? "light (no per-import timing)" : "CALL/RET each 120th Present",
            g->prefer_720p ? "720p override" : "config.cfg");
#endif
    while (!limit || g->presents < limit) {
        if (poll && !(progress % 256)) {
            uint64_t input_start = native_now_ns();
            if (!poll(g, data)) {
                g->stop = "stopped by user";
                break;
            }
            input_ns += native_now_ns() - input_start;
        }
        unsigned before = g->presents;
        if (!game_step(g))
            break;
        if (g->presents != before) {
            progress = 0;
            uint64_t audio_start = native_now_ns();
            audio_frame(g);
            uint64_t presentation_start = native_now_ns();
            audio_ns += presentation_start - audio_start;
            if (on_frame && !on_frame(g, data)) {
                if (!g->stop)
                    g->stop = "stopped by user";
                break;
            }
            uint64_t now = native_now_ns();
            presentation_ns += now - presentation_start;
            unsigned posed = g->software_skin_updates;
            g->software_skin_updates = 0;
            unsigned deformed = g->software_skin_deforms;
            g->software_skin_deforms = 0;
            if (posed < posed_min)
                posed_min = posed;
            if (posed > posed_max)
                posed_max = posed;
            if (deformed < deformed_min)
                deformed_min = deformed;
            if (deformed > deformed_max)
                deformed_max = deformed;
            unsigned frame = (g->presents - 1) % 30;
            frame_ns[frame] = now - last_frame;
            over_budget += frame_ns[frame] > 33333334;
            last_frame = now;
#ifdef FO_STEAM_GPU_TEST
            bool sharp_turn = g->pose_axis_cos[0] < 0.9659258f || g->pose_axis_cos[1] < 0.9659258f ||
                              g->pose_axis_cos[2] < 0.9659258f;
            if (posed && g->pose_frame == g->presents && (g->presents % 120 == 0 ||
                           (sharp_turn && (!last_pose_sample || g->presents - last_pose_sample >= 30)))) {
                fprintf(log, "Pose at Present #%u: world %.3f,%.3f,%.3f axis dots %.4f,%.4f,%.4f, "
                             "sticks %d,%d %d,%d, buttons %04x, %.1f ms guest delta, %.1f ms frame\n",
                        g->presents, g->pose_position[0], g->pose_position[1], g->pose_position[2],
                        g->pose_axis_cos[0], g->pose_axis_cos[1], g->pose_axis_cos[2],
                        g->pose_pad.lx, g->pose_pad.ly, g->pose_pad.rx, g->pose_pad.ry,
                        (unsigned)g->pose_pad.buttons, (double)g->pose_guest_delta * 1000, frame_ns[frame] / 1e6);
                last_pose_sample = g->presents;
            }
            budget_end_frame(g, frame_ns[frame], presentation_start - audio_start,
                             now - presentation_start, posed);
            trace_frame(g, frame_ns[frame], posed);
            if (g->sample_cpu) {
                fprintf(log, "CPU sample at Present #%u: %.2f ms translated x86, %.2f ms native imports including render setup\n",
                        g->presents, g->sampled_guest_ns / 1e6, g->sampled_import_ns / 1e6);
                g->sampled_guest_ns = g->sampled_import_ns = 0;
            }
            g->sample_cpu = !g->skip_call_trace && g->presents % 120 >= 118;
#endif
            if (frame == 29) {
                qsort(frame_ns, 30, sizeof frame_ns[0], compare_frame_times);
                unsigned width = g->frame_width, height = g->frame_height;
#ifdef __SWITCH__
                width = gpu_output_width(g);
                height = gpu_output_height(g);
#endif
                uint64_t render = g->render_ns - sample_render, elapsed = now - sample_start;
                uint64_t measured = render + audio_ns + presentation_ns + input_ns;
                uint64_t guest = elapsed > measured ? elapsed - measured : 0;
                fprintf(log, "Performance at Present #%u: %.1f ms/frame, %.1f ms CPU %s, %ux%u, "
                        "p95 %.1f ms, max %.1f ms, %u/30 above 33.3 ms, "
                        "%.1f ms audio, %.1f ms present callback, "
                        "%.1f ms guest and runtime, %.1f ms input polling, %u imports/frame\n",
                        g->presents, elapsed / 30000000.0,
                        render / 30000000.0, g->gpu ? "render setup" : "raster",
                        width, height, frame_ns[28] / 1e6, frame_ns[29] / 1e6, over_budget,
                        audio_ns / 30000000.0, presentation_ns / 30000000.0,
                        guest / 30000000.0, input_ns / 30000000.0, (g->calls - sample_calls) / 30);
                seen_skinning |= posed_max != 0;
                if (seen_skinning)
                    fprintf(log, "Software skin matrices at Present #%u: %u-%u updates per frame, %u-%u deforms\n",
                            g->presents, posed_min, posed_max, deformed_min, deformed_max);
                posed_min = UINT32_MAX;
                posed_max = 0;
                deformed_min = UINT32_MAX;
                deformed_max = 0;
                fflush(log);
                sample_start = now;
                sample_render = g->render_ns;
                sample_calls = g->calls;
                over_budget = 0;
                audio_ns = 0;
                presentation_ns = 0;
                input_ns = 0;
            }
#ifdef FO_STEAM_GPU_TEST
            budget_report_cost(native_now_ns() - now);
#endif
        } else if (++progress >= 2000000) {
            g->stop = "no Present within the dispatch budget";
            break;
        }
    }
    if (g->process_exited) {
        g->stop = g->exit_code ? "guest exited with error" : "guest exited normally";
        return !g->exit_code;
    }
    bool accepted = !g->stop && g->presented_draws && g->winmain && g->pixels;
    fprintf(log, "%u presents, %u imports, %llu bytes read, %u archive reads, %u texture uploads, %u draws, status: %s\n",
            g->presents, g->calls, (unsigned long long)g->file_bytes,
            g->archive_reads, g->uploads, g->presented_draws,
            accepted ? "first game-rendered frame" : g->stop ? g->stop : "no rendered frame");
    return accepted;
}

#ifdef __SWITCH__
#if FO_STEAM_EDITION
#define ASSET_PATH "sdmc:/switch/FreakOutNative/FreakOut Extreme Freeride"
#define LOG_DIR "sdmc:/switch/FreakOutSteam"
#ifdef FO_STEAM_GPU_TEST
#ifndef FO_X87_FIELDS
#error "Regenerate Steam blocks for 0.1.36 with native/generate.py (x87 control words)"
#endif
#define BUILD_NAME "FreakOut Steam 0.1.36 GPU test"
#define LOG_PATH LOG_DIR "/diagnostic-gpu-0.1.36.log"
#else
#define BUILD_NAME "FreakOut Steam 0.1.13 diagnostic"
#define LOG_PATH LOG_DIR "/diagnostic-0.1.13.log"
#endif
#else
#define ASSET_PATH "sdmc:/switch/FreakOutNative/demo"
#define LOG_DIR "sdmc:/switch/FreakOutNative"
#define BUILD_NAME "FreakOut 1.1.0"
#define LOG_PATH LOG_DIR "/boot.log"
#endif

typedef struct {
    PadState pad;
    Framebuffer fb;
    bool framebuffer_open, console_open;
    unsigned stick_directions;
} Output;

static bool poll_switch(Game *game, void *data)
{
    Output *out = data;
    if (!appletMainLoop())
        return false;
    padUpdate(&out->pad);
    FoXboxPad xbox = fo_nx_pad(&out->pad);
#if FO_STEAM_EDITION
    uint64_t pressed = padGetButtonsDown(&out->pad);
    if (pressed) {
        fprintf(game->log, "Pad down %016llx at Present #%u, guest PC %08x\n",
                (unsigned long long)pressed, game->presents, game->cpu.eip);
    }
    const int sticks[] = {xbox.lx, xbox.ly, xbox.rx, xbox.ry};
    unsigned directions = 0;
    for (unsigned i = 0; i < sizeof sticks / sizeof *sticks; ++i)
        directions |= (sticks[i] > 8192 ? 1u : sticks[i] < -8192 ? 2u : 0u) << (i * 2);
    if (directions != out->stick_directions) {
        out->stick_directions = directions;
        fprintf(game->log, "Sticks %d,%d %d,%d at Present #%u, guest PC %08x, DirectInput acquired=%d\n",
                xbox.lx, xbox.ly, xbox.rx, xbox.ry, game->presents, game->cpu.eip, game->controller_acquired);
    }
#endif
    if ((xbox.buttons & (FO_XBOX_BACK | FO_XBOX_START)) == (FO_XBOX_BACK | FO_XBOX_START))
        return false;
    game->controller_state = xbox;
    uint8_t keys[256] = {0};
    if (!game->controller_acquired)
        fo_pad_keyboard(&xbox, keys);
    game_keys(game, keys);
    return true;
}

static bool present_switch(Game *game, void *data)
{
    Output *out = data;
    if (!game->presented_draws)
        return true;
    if (out->console_open) {
        consoleExit(NULL);
        out->console_open = false;
    }
    if (game->gpu) {
        if (!gpu_present(game)) {
            game->stop = "deko3d could not present the live frame";
            return false;
        }
        if (game->gpu)
            return poll_switch(game, out);
    }
    if (!out->framebuffer_open) {
        if (R_FAILED(framebufferCreate(&out->fb, nwindowGetDefault(), game->frame_width, game->frame_height,
                                       PIXEL_FORMAT_RGBA_8888, 2))) {
            game->stop = "could not open the CPU framebuffer";
            return false;
        }
        if (R_FAILED(framebufferMakeLinear(&out->fb))) {
            framebufferClose(&out->fb);
            game->stop = "could not map the CPU framebuffer";
            return false;
        }
        out->framebuffer_open = true;
    }
    u32 stride;
    uint8_t *pixels = framebufferBegin(&out->fb, &stride);
    for (unsigned y = 0; y < game->frame_height; ++y)
        memcpy(pixels + y * stride, game->pixels + y * game->frame_width, game->frame_width * 4);
    framebufferEnd(&out->fb);
    return poll_switch(game, out);
}

int main(void)
{
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    Output out = {.console_open = true};
    padInitializeDefault(&out.pad);
    padUpdate(&out.pad);
    uint64_t launch_buttons = padGetButtons(&out.pad);
    bool use_gpu = !(launch_buttons & HidNpadButton_L);
    puts("FreakOut Extreme Freeride - ARM64");
    puts(BUILD_NAME);
    if (use_gpu)
        puts("Starting the deko3d 720p renderer.");
    consoleUpdate(NULL);
    const char *assets = ASSET_PATH;
#if FO_STEAM_EDITION
    if (access(ASSET_PATH "/FreakOut.exe", R_OK) && !access(LOG_DIR "/FreakOut.exe", R_OK))
        assets = LOG_DIR;
#endif
    mkdir(LOG_DIR, 0777);
#ifdef FO_STEAM_GPU_TEST
    FILE *log = session_log_open(LOG_PATH, 4L * 1024 * 1024);
#else
    FILE *log = fopen(LOG_PATH, "w");
#endif
    static char trace_buffer[32768];
    if (log)
        setvbuf(log, trace_buffer, _IOFBF, sizeof trace_buffer);
#ifdef FO_STEAM_GPU_TEST
    if (log) {
        extern char *fake_heap_start, *fake_heap_end;
        u64 total = 0, used = 0;
        Result rt = svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
        Result ru = svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
        fprintf(log, "\n=== FreakOut session epoch=%lld ===\n", (long long)time(NULL));
        fprintf(log, "Startup appletType=%d heapCapacity=%llu heapOverride=%u total=%llu "
                "used=%llu rc=%x/%x gameBytes=%zu guestBytes=%u crtBytes=%u\n",
                (int)appletGetAppletType(),
                (unsigned long long)((uintptr_t)fake_heap_end - (uintptr_t)fake_heap_start),
                (unsigned)envHasHeapOverride(), (unsigned long long)total, (unsigned long long)used,
                (unsigned)rt, (unsigned)ru, sizeof(Game), (unsigned)LOW_SIZE, (unsigned)RUNTIME_SIZE);
        fflush(log);
    }
#endif
    Game *game = calloc(1, sizeof *game);
    bool allocation_failed = !game;
    if (!game && log) {
        int error = errno;
        fprintf(log, "Allocation failed region=Game bytes=%zu errno=%d\n", sizeof *game, error);
        fflush(log);
    }
    if (game) {
        game->controller_enabled = FO_STEAM_EDITION && !(launch_buttons & HidNpadButton_R);
#ifdef FO_STEAM_GPU_TEST
        game->gpu_vertex_programs = !(launch_buttons & HidNpadButton_ZL);
        game->realtime_guest_clock = !(launch_buttons & HidNpadButton_ZR);
        game->prefer_720p = false;
        game->skip_call_trace = (launch_buttons & HidNpadButton_Y) == 0;
#else
        game->gpu_vertex_programs = !FO_STEAM_EDITION || (launch_buttons & HidNpadButton_ZL);
#endif
        if (log) {
            fprintf(log, BUILD_NAME " startup renderer: %s\nAssets: %s\nInput: %s\nVertex processing: %s\n",
                    use_gpu ? "deko3d" : "CPU", assets,
                    game->controller_enabled ? "Nintendo Switch Controller via DirectInput" : "Switch pad to PC keyboard",
                    use_gpu && game->gpu_vertex_programs ? "deko3d vertex shaders" : "CPU");
            fflush(log);
        }
        bool passed = run(game, assets, log ? log : stdout, 0, present_switch, poll_switch, &out, 2, use_gpu);
        if (!passed && log) {
            fprintf(log, "Stopped at Present #%u: %s\n", game->presents,
                    game->stop ? game->stop : "no rendered frame");
            fflush(log);
        }
        allocation_failed = !game->low || !game->runtime;
        gpu_close(game);
        game_close(game);
    }
    bool had_log = log != NULL;
    if (log)
        fclose(log);
    if (out.framebuffer_open)
        framebufferClose(&out.fb);
    if (!out.console_open)
        consoleInit(NULL);
    printf("FreakOut stopped at Present #%u.\n", game ? game->presents : 0);
    if (game && game->stop)
        printf("%s\n", game->stop);
    if (allocation_failed) {
        puts("Not enough memory to start FreakOut.");
        if (appletGetAppletType() == AppletType_LibraryApplet)
            puts("Launch hbmenu in full-memory application mode.");
    }
    free(game);
    if (had_log)
        puts("Details: " LOG_PATH);
    else
        puts("Could not open diagnostic log.");
    puts("Press + to exit.");
    while (appletMainLoop()) {
        padUpdate(&out.pad);
        if (padGetButtonsDown(&out.pad) & HidNpadButton_Plus)
            break;
        consoleUpdate(NULL);
    }
    consoleExit(NULL);
    return 0;
}
#else
static bool save_ppm(const Game *game, const char *path)
{
    FILE *image = fopen(path, "wb");
    if (!image)
        return false;
    fprintf(image, "P6\n%u %u\n255\n", game->frame_width, game->frame_height);
    for (unsigned i = 0; i < game->frame_width * game->frame_height; ++i) {
        uint32_t color = game->pixels[i];
        unsigned char rgb[] = {color, color >> 8, color >> 16};
        fwrite(rgb, 1, sizeof rgb, image);
    }
    bool saved = !ferror(image);
    return fclose(image) == 0 && saved;
}

typedef struct {
    FILE *fp;
    unsigned frame, control;
    int value;
    enum { SCRIPT_KEY, SCRIPT_BUTTON, SCRIPT_STICK, SCRIPT_TRIGGER } kind;
    bool active;
    FoXboxPad pad;
    uint8_t keys[256];
} Script;

static void read_input(Script *script)
{
    char name[16], *end;
    script->active = false;
    if (!script->fp || fscanf(script->fp, "%u %15s %d", &script->frame, name, &script->value) != 3)
        return;
    const char *number = name;
    unsigned max_control = 255;
    int minimum = 0, maximum = 1;
    script->kind = SCRIPT_KEY;
    if (name[1] == ':') {
        number += 2;
        switch (name[0]) {
        case 'p': script->kind = SCRIPT_BUTTON; max_control = UINT16_MAX; break;
        case 's': script->kind = SCRIPT_STICK; max_control = 3; minimum = INT16_MIN; maximum = INT16_MAX; break;
        case 't': script->kind = SCRIPT_TRIGGER; max_control = 1; maximum = UINT8_MAX; break;
        default: return;
        }
    }
    unsigned long control = strtoul(number, &end, 16);
    script->active = end != number && !*end && control <= max_control &&
                     script->value >= minimum && script->value <= maximum;
    script->control = control;
}

static bool script_frame(Game *game, void *data)
{
    Script *script = data;
    static const struct { unsigned scan; uint16_t button; } bindings[] = {
        {FO_DIK_RETURN, FO_XBOX_A}, {FO_DIK_ESCAPE, FO_XBOX_B}, {FO_DIK_SPACE, FO_XBOX_X},
        {FO_DIK_UP, FO_XBOX_UP}, {FO_DIK_DOWN, FO_XBOX_DOWN},
        {FO_DIK_LEFT, FO_XBOX_LEFT}, {FO_DIK_RIGHT, FO_XBOX_RIGHT},
    };
    while (script->active && script->frame <= game->presents) {
        unsigned control = script->control;
        switch (script->kind) {
        case SCRIPT_KEY:
            script->keys[control] = script->value ? 128 : 0;
            break;
        case SCRIPT_BUTTON:
            if (script->value)
                script->pad.buttons |= control;
            else
                script->pad.buttons &= ~control;
            break;
        case SCRIPT_STICK: {
            int16_t *axes[] = {&script->pad.lx, &script->pad.ly, &script->pad.rx, &script->pad.ry};
            *axes[control] = script->value;
            break;
        }
        case SCRIPT_TRIGGER:
            *(control ? &script->pad.right_trigger : &script->pad.left_trigger) = script->value;
            break;
        }
        game->controller_state = script->pad;
        for (unsigned i = 0; i < sizeof bindings / sizeof *bindings; ++i) {
            if (script->keys[bindings[i].scan])
                game->controller_state.buttons |= bindings[i].button;
        }
        if (!game->controller_acquired) {
            uint8_t keys[256];
            fo_pad_keyboard(&script->pad, keys);
            for (unsigned i = 0; i < sizeof keys; ++i)
                keys[i] |= script->keys[i];
            game_keys(game, keys);
        }
        read_input(script);
    }
    return true;
}

int main(int argc, char **argv)
{
    if (argc < 2 || argc > 5)
        return 1;
    unsigned frames = argc >= 4 ? strtoul(argv[3], NULL, 10) : 7;
    if (!frames)
        return 1;
    Game *game = calloc(1, sizeof *game);
    if (!game)
        return 1;
    const char *direct_input = getenv("FREAKOUT_DIRECTINPUT");
    game->controller_enabled = FO_STEAM_EDITION && (!direct_input || !strcmp(direct_input, "1"));
    const char *realtime = getenv("FREAKOUT_REALTIME");
    game->realtime_guest_clock = realtime && !strcmp(realtime, "1");
    const char *prefer_720p = getenv("FREAKOUT_720P");
    game->prefer_720p = FO_STEAM_EDITION && prefer_720p && !strcmp(prefer_720p, "1");
    game->skip_call_trace = getenv("FREAKOUT_NO_TRACE") != NULL;
    Script script = {.fp = argc >= 5 ? fopen(argv[4], "r") : NULL};
    if (argc >= 5 && !script.fp) {
        free(game);
        return 1;
    }
    read_input(&script);
    const char *half_resolution = getenv("FREAKOUT_HALF_RESOLUTION");
    unsigned divisor = half_resolution && !strcmp(half_resolution, "1") ? 2 : 1;
    bool passed = run(game, argv[1], stdout, frames, script_frame, NULL, &script, divisor, false);
    if (passed && argc >= 3)
        passed = save_ppm(game, argv[2]);
    if (script.fp)
        fclose(script.fp);
    game_close(game);
    free(game);
    return passed ? 0 : 1;
}
#endif
