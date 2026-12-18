#include "game.h"
#include <string.h>
#include <strings.h>

#define IS(s) (!strcmp(name, (s)))
#define MODULE 0x2d180001u
#define BAD_FORMAT 0x80070057u
#define NOT_ACQUIRED 0x8007000cu

enum {
    PAD_STATE_BYTES = 272, INSTANCE_BYTES = 580, OBJECT_BYTES = 312,
    AXIS_COUNT = 5, BUTTON_COUNT = 12, POV_COUNT = 1,
};
static const uint8_t pad_guid[16] = {
    0x53,0x77,0x69,0x74,0x63,0x68,0x46,0x4f,0x82,0x6a,0xd4,0x09,0xca,0xca,0x10,0x01,
};

static bool call_enum(Game *g)
{
    g->cpu = g->input_enum.caller;
    push32(&g->cpu, g->input_enum.context);
    push32(&g->cpu, g->input_enum.data + g->input_enum.index * g->input_enum.stride);
    push32(&g->cpu, INPUT_ENUM_RETURN);
    g->cpu.eip = g->input_enum.callback;
    return true;
}

bool input_enum_return(Game *g)
{
    if (!g->input_enum.data)
        return false;
    if (g->cpu.eax && ++g->input_enum.index < g->input_enum.count)
        return call_enum(g);
    g->cpu = g->input_enum.caller;
    guest_release(g, g->input_enum.data);
    g->input_enum.data = 0;
    return result(g, 0, g->input_enum.pop);
}

static uint32_t begin_enum(Game *g, uint32_t callback, uint32_t context,
                          unsigned stride, unsigned count, unsigned pop)
{
    if (!has_block(callback) || g->input_enum.data)
        return 0;
    uint32_t data = allocate(g, stride * count);
    if (!data)
        return 0;
    g->input_enum.caller = g->cpu;
    g->input_enum.callback = callback;
    g->input_enum.context = context;
    g->input_enum.data = data;
    g->input_enum.stride = stride;
    g->input_enum.count = count;
    g->input_enum.index = 0;
    g->input_enum.pop = pop;
    memset(guest_pointer(data), 0, stride * count);
    return data;
}

static bool enumerate_controller(Game *g, uint32_t type, uint32_t callback)
{
    if (!g->controller_enabled || (type && type != 4 && (type & 255) != 0x15))
        return result(g, 0, 20);
    uint32_t data = begin_enum(g, callback, arg(g, 3), INSTANCE_BYTES, 1, 20);
    if (!data) {
        fprintf(g->log, "DirectInput controller enumeration unavailable at callback %08x\n", callback);
        return result(g, 0, 20);
    }
    static const char name[] = "Nintendo Switch Controller";
    wr32(data, INSTANCE_BYTES);
    memcpy(guest_pointer(data + 4), pad_guid, sizeof pad_guid);
    memcpy(guest_pointer(data + 20), pad_guid, sizeof pad_guid);
    wr32(data + 36, 0x00010215u); // HID gamepad, standard subtype
    memcpy(guest_pointer(data + 40), name, sizeof name);
    memcpy(guest_pointer(data + 300), name, sizeof name);
    wr16(data + 576, 1);
    wr16(data + 578, 5);
    return call_enum(g);
}

static void input_object(uint32_t address, unsigned guid, unsigned offset, unsigned type,
                         const char *name, unsigned usage_page, unsigned usage)
{
    static const uint8_t guid_suffix[] = {0xf3,0xc9,0xcf,0x11,0xbf,0xc7,0x44,0x45,0x53,0x54,0,0};
    wr32(address, OBJECT_BYTES);
    wr32(address + 4, 0xa36d0200u | guid);
    memcpy(guest_pointer(address + 8), guid_suffix, sizeof guid_suffix);
    wr32(address + 20, offset);
    wr32(address + 24, type);
    memcpy(guest_pointer(address + 32), name, strlen(name) + 1);
    wr16(address + 308, usage_page);
    wr16(address + 310, usage);
}

static bool enumerate_objects(Game *g, uint32_t callback, uint32_t context, unsigned filter)
{
    static const uint16_t ids[] = {0xe0, 0xe1, 0xe2, 0xf4, 0xf5};
    static const char *names[] = {"X", "Y", "Z", "Rx", "Ry"};
    unsigned axes = !filter || (filter & 2) ? AXIS_COUNT : 0;
    unsigned buttons = !filter || (filter & 4) ? BUTTON_COUNT : 0;
    unsigned pov = !filter || (filter & 16) ? POV_COUNT : 0;
    unsigned count = axes + buttons + pov;
    if (!count)
        return result(g, 0, 16);
    uint32_t data = begin_enum(g, callback, context, OBJECT_BYTES, count, 16);
    if (!data)
        return result(g, BAD_FORMAT, 16);
    for (unsigned i = 0; i < axes; i++)
        input_object(data + i * OBJECT_BYTES, ids[i], i * 4, i << 8 | 2, names[i], 1, 0x30 + i);
    for (unsigned i = 0; i < buttons; i++) {
        char name[16];
        snprintf(name, sizeof name, "Button %u", i + 1);
        input_object(data + (axes + i) * OBJECT_BYTES, 0xf0, 48 + i, i << 8 | 4, name, 9, i + 1);
    }
    if (pov)
        input_object(data + (axes + buttons) * OBJECT_BYTES, 0xf2, 32, 16, "D-Pad", 1, 0x39);
    return call_enum(g);
}

static bool controller_property(Game *g, uint32_t property, uint32_t address)
{
    const uint8_t *header = address ? game_bytes(g, address, 16) : NULL;
    unsigned size = property == 4 ? 24 : 20;
    if (!header || rd32(address + 4) != 16)
        return result(g, BAD_FORMAT, 12);
    if (property != 4 && property != 5)
        return result(g, 0, 12);
    if (rd32(address) != size || !game_bytes(g, address, size))
        return result(g, BAD_FORMAT, 12);
    uint32_t id = rd32(address + 8), how = rd32(address + 12);
    int32_t first = rd32(address + 16), last = property == 4 ? (int32_t)rd32(address + 20) : 0;
    if ((property == 4 && first >= last) || (property == 5 && (first < 0 || first > 10000)) || how > 2)
        return result(g, BAD_FORMAT, 12);
    for (unsigned i = 0; i < sizeof g->controller_axes / sizeof *g->controller_axes; i++) {
        if ((how == 1 && id != i * 4) || (how == 2 && (id & 0x00ffff00u) != i << 8))
            continue;
        if (property == 4) {
            g->controller_axes[i].minimum = first;
            g->controller_axes[i].maximum = last;
            g->controller_axes[i].has_range = true;
        } else {
            g->controller_axes[i].dead_zone = first;
        }
    }
    return result(g, 0, 12);
}

static int32_t axis_value(const Game *g, unsigned axis, int raw)
{
    int64_t minimum = g->controller_axes[axis].has_range ? g->controller_axes[axis].minimum : 0;
    int64_t maximum = g->controller_axes[axis].has_range ? g->controller_axes[axis].maximum : 65535;
    int64_t center = minimum + (maximum - minimum + 1) / 2;
    int limit = raw < 0 ? 32768 : 32767;
    int threshold = g->controller_axes[axis].dead_zone * limit / 10000;
    int magnitude = raw < 0 ? -raw : raw;
    if (magnitude <= threshold)
        return center;
    int64_t span = raw < 0 ? minimum - center : maximum - center;
    return center + span * (magnitude - threshold) / (limit - threshold);
}

static bool controller_state(Game *g, unsigned bytes, uint32_t address)
{
    if (!g->controller_acquired)
        return result(g, NOT_ACQUIRED, 12);
    uint8_t *out = address ? game_bytes(g, address, bytes) : NULL;
    if (!out || bytes != PAD_STATE_BYTES || g->controller_size != bytes)
        return result(g, BAD_FORMAT, 12);
    const FoXboxPad *pad = &g->controller_state;
    int right_y = pad->ry == INT16_MIN ? INT16_MAX : -pad->ry;
    const int axes[] = {pad->lx, pad->ly == INT16_MIN ? INT16_MAX : -pad->ly,
                        (pad->left_trigger - pad->right_trigger) * 128, pad->rx, right_y};
    uint32_t state[PAD_STATE_BYTES / 4] = {0};
    for (unsigned i = 0; i < sizeof axes / sizeof *axes; i++)
        state[i] = axis_value(g, i, axes[i]);
    // The Steam game's older controller decoder reads the right stick from Rz and slider 0.
    state[5] = state[3];
    state[6] = state[4];
    state[8] = fo_pad_pov(pad);
    state[9] = state[10] = state[11] = UINT32_MAX;
    static const uint16_t buttons[] = {
        FO_XBOX_A, FO_XBOX_B, FO_XBOX_X, FO_XBOX_Y, FO_XBOX_LB, FO_XBOX_RB,
        FO_XBOX_BACK, FO_XBOX_START, FO_XBOX_LS, FO_XBOX_RS,
    };
    uint8_t *pressed = (uint8_t *)state + 48;
    for (unsigned i = 0; i < sizeof buttons / sizeof *buttons; i++)
        pressed[i] = pad->buttons & buttons[i] ? 0x80 : 0;
    pressed[10] = pad->left_trigger > 127 ? 0x80 : 0;
    pressed[11] = pad->right_trigger > 127 ? 0x80 : 0;
    uint32_t mask = 0;
    for (unsigned i = 0; i < 12; ++i)
        mask |= (uint32_t)(pressed[i] != 0) << i;
    ++g->stats.reads;
    g->stats.down += __builtin_popcount(mask & ~g->pad_last);
    g->stats.up += __builtin_popcount(g->pad_last & ~mask);
    g->stats.held += !!(mask & g->pad_last);
#ifdef FO_STEAM_GPU_TEST
    if (mask != g->pad_last && g->stats.down + g->stats.up <= 24)
        fprintf(g->log, "Pad state #%u caller=%08x prev=%03x now=%03x read=%u\n",
                g->presents + 1, rd32(g->cpu.esp), g->pad_last, mask, g->stats.reads);
#endif
    g->pad_last = mask;
    memcpy(out, state, bytes);
    return result(g, 0, 12);
}

static bool controller_call(Game *g, const char *name, uint32_t b)
{
    if (IS("AddRef"))
        return result(g, ++g->controller_refs, 4);
    if (IS("Release") && g->controller_refs) {
        if (!--g->controller_refs) {
            g->controller_acquired = false;
            g->controller_size = 0;
            memset(g->controller_axes, 0, sizeof g->controller_axes);
        }
        return result(g, g->controller_refs, 4);
    }
    if (IS("EnumObjects"))
        return enumerate_objects(g, b, arg(g, 2), arg(g, 3));
    if (IS("GetCapabilities")) {
        const uint32_t caps[] = {44, 1, 0x00010215u, AXIS_COUNT, BUTTON_COUNT, POV_COUNT, 0, 0, 0, 0, 0};
        void *out = b ? game_bytes(g, b, sizeof caps) : NULL;
        if (!out || rd32(b) != sizeof caps)
            return result(g, BAD_FORMAT, 8);
        memcpy(out, caps, sizeof caps);
        return result(g, 0, 8);
    }
    if (IS("SetProperty"))
        return controller_property(g, b, arg(g, 2));
    if (IS("SetDataFormat")) {
        if (!b || !game_bytes(g, b, 24) || rd32(b) != 24 || rd32(b + 12) != PAD_STATE_BYTES)
            return result(g, BAD_FORMAT, 8);
        g->controller_size = PAD_STATE_BYTES;
        return result(g, 0, 8);
    }
    if (IS("SetCooperativeLevel"))
        return result(g, 0, 12);
    if (IS("Acquire") || IS("Unacquire")) {
        g->controller_acquired = IS("Acquire") && g->controller_size;
        if (g->controller_acquired)
            fprintf(g->log, "DirectInput controller acquired at Present #%u\n", g->presents);
        return result(g, g->controller_acquired || IS("Unacquire") ? 0 : BAD_FORMAT, 4);
    }
    if (IS("Poll"))
        return result(g, g->controller_acquired ? 0 : NOT_ACQUIRED, 4);
    if (IS("GetDeviceState"))
        return controller_state(g, b, arg(g, 2));
    return false;
}

bool input_dispatch(Game *g, const Import *call)
{
    const char *name = call->name;
    uint32_t a = arg(g, 0), b = arg(g, 1);
    if ((IS("LoadLibraryA") || IS("GetModuleHandleA")) && a &&
        !strcasecmp((const char *)guest_pointer(a), "dinput8.dll"))
        return result(g, MODULE, 4);
    if (IS("FreeLibrary") && a == MODULE)
        return result(g, 1, 4);
    if (IS("GetProcAddress") && a == MODULE) {
        bool match = b > 0xffff && !strcmp((const char *)guest_pointer(b), "DirectInput8Create");
        return result(g, match ? add_import(g, "dinput8.dll", "DirectInput8Create") : 0, 8);
    }
    if (IS("DirectInput8Create")) {
        if (b != 0x800 || !arg(g, 3) || arg(g, 4))
            return result(g, BAD_FORMAT, 20);
        if (!g->input)
            g->input = make_interface(g, &di_root);
        if (!g->input)
            return false;
        ++g->input_refs;
        wr32(arg(g, 3), g->input);
        return result(g, 0, 20);
    }
    if (!strcmp(call->dll, di_root.dll) && a == g->input) {
        if (IS("AddRef"))
            return result(g, ++g->input_refs, 4);
        if (IS("Release") && g->input_refs)
            return result(g, --g->input_refs, 4);
        if (IS("EnumDevices"))
            return enumerate_controller(g, b, arg(g, 2));
        if (IS("CreateDevice")) {
            static const uint8_t guid[] = {0x2b,0x1d,0x6f,0xa0,0xd5,0xcf,0x11,0xbf,0xc7,0x44,0x45,0x53,0x54,0,0};
            const uint8_t *device = b ? game_bytes(g, b, 16) : NULL;
            if (!device || !arg(g, 2) || !game_bytes(g, arg(g, 2), 4))
                return result(g, BAD_FORMAT, 16);
            if (g->controller_enabled && !memcmp(device, pad_guid, sizeof pad_guid)) {
                if (!g->controller)
                    g->controller = make_interface(g, &di_device);
                if (!g->controller)
                    return false;
                ++g->controller_refs;
                wr32(arg(g, 2), g->controller);
                return result(g, 0, 16);
            }
            uint8_t type = rd8(b);
            if ((type != 0x61 && type != 0x60) || memcmp(guest_pointer(b + 1), guid, sizeof guid))
                return result(g, 0x80040154, 16);
            uint32_t *handle = type == 0x61 ? &g->keyboard : &g->mouse;
            if (!*handle)
                *handle = make_interface(g, &di_device);
            if (!*handle)
                return false;
            wr32(arg(g, 2), *handle);
            return result(g, 0, 16);
        }
    }
    if (!strcmp(call->dll, di_device.dll) && a && a == g->controller && g->controller_refs)
        return controller_call(g, name, b);
    if (!strcmp(call->dll, di_device.dll) && a && (a == g->keyboard || a == g->mouse)) {
        bool keyboard = a == g->keyboard;
        bool *acquired = keyboard ? &g->key_acquired : &g->mouse_acquired;
        uint32_t *size = keyboard ? &g->key_size : &g->mouse_size;
        if (IS("Acquire") || IS("Unacquire")) {
            *acquired = IS("Acquire");
            return result(g, 0, 4);
        }
        if (IS("SetDataFormat")) {
            *size = rd32(b + 12);
            return result(g, 0, 8);
        }
        if (IS("SetProperty") || IS("SetCooperativeLevel"))
            return result(g, 0, 12);
        if (IS("GetDeviceState") && *acquired && *size == b && b <= 256) {
            uint8_t *target = guest_pointer(arg(g, 2));
            memset(target, 0, b);
            if (keyboard)
                memcpy(target, g->keys, b);
            return result(g, 0, 12);
        }
        if (IS("Poll") && *acquired)
            return result(g, 0, 4);
    }
    return false;
}

void game_keys(Game *g, const uint8_t keys[256])
{
    static const struct { uint8_t scan, vk; } bindings[] = {
        {0x01, 0x1b}, {0x1c, 0x0d}, {0x39, 0x20},
        {0xc8, 0x26}, {0xcb, 0x25}, {0xcd, 0x27}, {0xd0, 0x28},
    };
    for (unsigned i = 0; g->window_count && i < sizeof bindings / sizeof *bindings; ++i) {
        uint32_t scan = bindings[i].scan, vk = bindings[i].vk;
        if (keys[scan] == g->virtual_keys[vk])
            continue;
        bool pressed = keys[scan] != 0;
        uint32_t flags = 1 | (scan & 127) << 16 | (scan & 128 ? 0x01000000 : 0);
        flags |= pressed ? 0 : 0xc0000000;
        FreakOutMessage message = {
            .hwnd = 0x200, .message = pressed ? 0x100 : 0x101,
            .wparam = vk, .lparam = flags, .time = g->idle_polls,
        };
        if (freakout_post_message(&g->messages, message))
            g->virtual_keys[vk] = keys[scan];
    }
    memcpy(g->keys, keys, sizeof g->keys);
}
