#include "game.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

enum { BUFFER_BYTES = 2 * 1024 * 1024 };

uint64_t native_now_ns(void)
{
    struct timespec value;
    clock_gettime(CLOCK_MONOTONIC, &value);
    return (uint64_t)value.tv_sec * 1000000000 + value.tv_nsec;
}

static uint32_t call(Game *game, const char *dll, const char *name, const uint32_t arguments[], unsigned count)
{
    unsigned slot = 0;
    for (; slot < game->import_count; ++slot)
        if (!strcasecmp(game->imports[slot].dll, dll) && !strcmp(game->imports[slot].name, name))
            break;
    assert(slot < game->import_count);
    game->cpu.esp = STACK;
    game->cpu.eip = API_BASE + slot * 16;
    wr32(STACK, PE_BASE);
    for (unsigned i = 0; i < count; ++i)
        wr32(STACK + (i + 1) * 4, arguments[i]);
    assert(game_step(game) && game->cpu.eip == PE_BASE);
    assert(game->cpu.esp == STACK + (count + 1) * 4);
    return game->cpu.eax;
}

static void file_test(Game *game, uint32_t data)
{
    strcpy((char *)guest_pointer(data), "FILEMAP.TXT");
    const char *kernel = "KERNEL32.dll";
    uint32_t size_address = data + 1024, read_address = size_address + 8;
    uint32_t handle = call(game, kernel, "CreateFileA", (uint32_t[]){data, 0x80000000u, 1, 0, 3, 0, 0}, 7);
    assert(handle != UINT32_MAX);
    FILE *source = open_asset(game, "filemap.txt");
    assert(source);
    uint8_t expected[65536];
    size_t bytes = fread(expected, 1, sizeof expected, source);
    assert(bytes && feof(source));
    fclose(source);
    assert(call(game, kernel, "GetFileSize", (uint32_t[]){handle, size_address}, 2) == bytes);
    assert(rd32(size_address) == 0);
    uint32_t output = read_address + 4;
    assert(call(game, kernel, "ReadFile", (uint32_t[]){handle, output, sizeof expected, read_address, 0}, 5));
    assert(rd32(read_address) == bytes && !memcmp(guest_pointer(output), expected, bytes));
    assert(call(game, kernel, "ReadFile", (uint32_t[]){handle, output, 1, read_address, 0}, 5));
    assert(rd32(read_address) == 0);
    assert(call(game, kernel, "CloseHandle", &handle, 1));
    assert(!call(game, kernel, "ReadFile", (uint32_t[]){handle, output, 1, read_address, 0}, 5));
    assert(call(game, kernel, "GetLastError", NULL, 0) == 6);
}

static void image_test(Game *game, uint32_t data)
{
    // One 4x4 DXT1 level, eight bytes of block data.
    uint32_t dds[34] = {
        [0] = 0x20534444, [1] = 124, [2] = 0x81007, [3] = 4, [4] = 4, [5] = 8,
        [19] = 32, [20] = 4, [21] = 0x31545844, [27] = 0x1000,
        [32] = 0xf800, [33] = 0,
    };
    memcpy(guest_pointer(data), dds, sizeof dds);
    const char *d3dx = "d3dx9_30.dll";
    uint32_t output = data + 256;
    assert(!call(game, d3dx, "D3DXGetImageInfoFromFileInMemory", (uint32_t[]){data, sizeof dds, output}, 3));
    assert(rd32(output) == 4 && rd32(output + 4) == 4 && rd32(output + 12) == 1 &&
           rd32(output + 16) == dds[21] && rd32(output + 20) == 3 && rd32(output + 24) == 4);

    game->device = make_interface(game, &d3d_device);
    assert(game->device);
    assert(!call(game, d3dx, "D3DXCreateTextureFromFileInMemory",
                 (uint32_t[]){game->device, data, sizeof dds, output}, 4));
    Texture *texture = &game->textures[0];
    assert(texture->handle && texture->handle == rd32(output) && texture->levels == 1);
    assert(!memcmp(guest_pointer(texture->mip[0].data), dds + 32, 8));
    uint32_t *pixels = decode_texture(game, &texture->mip[0]);
    assert(pixels && pixels[0] == 0xff0000ffu);
    free(pixels);
    assert(!d3d_texture_release(game, texture));

    assert(call(game, d3dx, "D3DXCreateTextureFromFileInMemory",
                (uint32_t[]){game->device, data, sizeof dds - 1, output}, 4) == 0x88760b59u);
    assert(!rd32(output) && !texture->handle);
    uint32_t vs = call(game, d3dx, "D3DXGetVertexShaderProfile", &game->device, 1);
    uint32_t ps = call(game, d3dx, "D3DXGetPixelShaderProfile", &game->device, 1);
    assert(!strcmp((char *)guest_pointer(vs), "vs_2_0") && !strcmp((char *)guest_pointer(ps), "ps_2_0"));

    FILE *source = open_asset(game, "Data/Common/Shaders/DX9/Normal_Specular_Basic_Dark.vsh");
    assert(source);
    uint32_t source_bytes = fread(guest_pointer(data), 1, 16384, source);
    assert(source_bytes && feof(source));
    fclose(source);
    output = data + 16384;
    assert(!call(game, d3dx, "D3DXAssembleShader",
                 (uint32_t[]){data, source_bytes, 0, 0, 0, output, 0}, 7));
    uint32_t code = rd32(output);
    assert(code && call(game, "ID3DXBuffer", "GetBufferSize", &code, 1) >= 8);
    assert(!call(game, "ID3DXBuffer", "Release", &code, 1));
}

static unsigned image_bundle_test(Game *game, uint32_t data, const char *path)
{
    FILE *bundle = fopen(path, "rb");
    assert(bundle);
    uint32_t size, output = data + BUFFER_BYTES;
    unsigned tests = 0;
    const char *d3dx = "d3dx9_30.dll";
    while (fread(&size, sizeof size, 1, bundle) == 1) {
        assert(size <= BUFFER_BYTES && fread(guest_pointer(data), 1, size, bundle) == size);
        assert(!call(game, d3dx, "D3DXGetImageInfoFromFileInMemory", (uint32_t[]){data, size, output}, 3));
        unsigned levels = rd32(output + 12);
        assert(!call(game, d3dx, "D3DXCreateTextureFromFileInMemory",
                     (uint32_t[]){game->device, data, size, output}, 4));
        Texture *texture = &game->textures[0];
        assert(texture->handle && texture->handle == rd32(output) && texture->levels == levels);
        const uint8_t *payload = guest_pointer(data + 128);
        for (unsigned i = 0; i < levels; ++i) {
            unsigned bytes = surface_bytes(&texture->mip[i]);
            assert(!memcmp(payload, guest_pointer(texture->mip[i].data), bytes));
            payload += bytes;
        }
        assert(!d3d_texture_release(game, texture));
        ++tests;
    }
    assert(feof(bundle) && tests);
    fclose(bundle);
    return tests;
}

static void tga_and_lock_test(Game *game, uint32_t data)
{
    const uint8_t tga[] = {
        0, 0, 10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 2, 0, 24, 16,
        0x80, 0, 0, 255, 2, 0, 255, 0, 255, 0, 0, 255, 255, 255,
    };
    const uint32_t expected[] = {0xffffffffu, 0xffff0000u, 0xff00ff00u, 0xff0000ffu};
    const char *d3dx = "d3dx9_30.dll", *d3d = "IDirect3DTexture9";
    uint32_t output = data + 256, rectangle = data + 512;
    memcpy(guest_pointer(data), tga, sizeof tga);
    assert(!call(game, d3dx, "D3DXGetImageInfoFromFileInMemory", (uint32_t[]){data, sizeof tga, output}, 3));
    assert(rd32(output) == 2 && rd32(output + 4) == 2 && rd32(output + 24) == 2);
    assert(call(game, d3dx, "D3DXCreateTextureFromFileInMemory",
                (uint32_t[]){game->device, data, sizeof tga - 1, output}, 4) == 0x88760b59u);
    assert(!call(game, d3dx, "D3DXCreateTextureFromFileInMemory",
                 (uint32_t[]){game->device, data, sizeof tga, output}, 4));
    Texture *texture = &game->textures[0];
    Surface *surface = &texture->mip[0];
    uint32_t *pixels = decode_texture(game, surface);
    assert(pixels && !memcmp(pixels, expected, sizeof expected));
    free(pixels);

    uint32_t generation = surface->gpu_generation;
    memcpy(guest_pointer(rectangle), &(D3DRect){1, 0, 2, 1}, sizeof(D3DRect));
    assert(!call(game, d3d, "LockRect", (uint32_t[]){texture->handle, 0, output, rectangle, 0x10}, 5));
    assert(rd32(output) == 8 && rd32(output + 4) == surface->data + 3);
    assert(!call(game, d3d, "UnlockRect", (uint32_t[]){texture->handle, 0}, 2));
    assert(surface->gpu_generation == generation);
    assert(!d3d_texture_release(game, texture));

    texture = d3d_texture_create(game, 8, 8, 2, 0, 0x31545844u, 1);
    assert(texture && texture->mip[0].mip_count == 2);
    surface = &texture->mip[0];
    memcpy(guest_pointer(rectangle), &(D3DRect){4, 4, 8, 8}, sizeof(D3DRect));
    assert(call(game, d3d, "LockRect", (uint32_t[]){texture->handle, 0, output, rectangle, 0x2000}, 5) ==
           0x8876086cu);
    assert(!call(game, d3d, "LockRect", (uint32_t[]){texture->handle, 0, output, rectangle, 0}, 5));
    assert(rd32(output) == 16 && rd32(output + 4) == surface->data + 24);
    memset(guest_pointer(surface->data), 0, surface_bytes(surface));
    assert(!call(game, d3d, "UnlockRect", (uint32_t[]){texture->handle, 0}, 2));
    assert(surface->gpu_generation && !d3d_texture_release(game, texture));
}

static void audio_test(Game *game, uint32_t data, const char *capture, const char *asset_wave)
{
    const char *fmod = "fmod.dll";
    uint32_t wave[] = {0x46464952, 836, 0x45564157, 0x20746d66, 16, 0x10001,
                       8000, 8000, 0x80001, 0x61746164, 800};
    memcpy(guest_pointer(data), wave, sizeof wave);
    memset(guest_pointer(data + sizeof wave), 192, 800);
    assert(call(game, fmod, "_FSOUND_Init@12", (uint32_t[]){48000, 32, 0}, 3));
    call(game, fmod, "_FSOUND_SetSpeakerMode@4", (uint32_t[]){2}, 1);
    uint32_t sample = call(game, fmod, "_FSOUND_Sample_Load@20",
                          (uint32_t[]){UINT32_MAX, data, 0x8000, 0, sizeof wave + 800}, 5);
    assert(sample);
    memset(guest_pointer(data), 0, sizeof wave + 800);
    assert(!call(game, fmod, "_FSOUND_Sample_Load@20",
                 (uint32_t[]){UINT32_MAX, data, 0x8000, 0, sizeof wave + 800}, 5));
    assert(call(game, fmod, "_FSOUND_GetError@0", NULL, 0) == 10);
    uint32_t voice = call(game, fmod, "_FSOUND_PlaySound@8", (uint32_t[]){UINT32_MAX, sample}, 2);
    assert(voice < 32);
    assert(call(game, fmod, "_FSOUND_SetPan@8", (uint32_t[]){voice, 0}, 2));
    audio_frame(game);
    call(game, fmod, "_FSOUND_Sample_Free@4", &sample, 1);
    assert(call(game, fmod, "_FSOUND_PlaySound@8", (uint32_t[]){UINT32_MAX, sample}, 2) == UINT32_MAX);
    audio_frame(game);
    if (asset_wave) {
        assert(strlen(asset_wave) < 1024);
        strcpy((char *)guest_pointer(data), asset_wave);
        sample = call(game, fmod, "_FSOUND_Sample_Load@20", (uint32_t[]){UINT32_MAX, data, 0x1000, 0, 0}, 5);
        assert(sample);
        call(game, fmod, "_FSOUND_Sample_Free@4", &sample, 1);
    }
    call(game, fmod, "_FSOUND_Close@0", NULL, 0);

    FILE *audio = fopen(capture, "rb");
    assert(audio && !fseek(audio, 44, SEEK_SET));
    int16_t pcm[800][2];
    assert(fread(pcm, sizeof pcm[0], 800, audio) == 800);
    assert(pcm[200][0] > 1000);
    for (unsigned i = 0; i < 800; ++i)
        assert(pcm[i][0] == pcm[i][1]);
    fclose(audio);
}

int main(int argc, char **argv)
{
    assert(argc >= 3 && argc <= 5 && !setenv("FREAKOUT_AUDIO_WAV", argv[2], 1));
    Game *game = calloc(1, sizeof *game);
    assert(game && game_init(game, argv[1], stdout));
    game->cpu.eip = API_BASE;
    assert(advance(game->low, game->runtime, &game->cpu) == API_BASE);
    uint32_t buffer = allocate(game, BUFFER_BYTES + 32);
    assert(buffer);
    file_test(game, buffer);
    image_test(game, buffer);
    tga_and_lock_test(game, buffer);
    if (argc >= 4)
        printf("Verified %u DDS images from supplied asset bundle\n", image_bundle_test(game, buffer, argv[3]));
    audio_test(game, buffer, argv[2], argc == 5 ? argv[4] : NULL);
    game_close(game);
    free(game);
}
