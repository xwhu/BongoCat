#include "linux_evdev_internal.h"

#ifdef __linux__
#include <errno.h>
#include <linux/input.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>

// Only the main thread may query SDL's keymap. Publish a copy for evdev.
static const struct { unsigned code; SDL_Scancode scan; SDL_Keycode key; } layout_keys[] = {
#define PAIR(linux, sdl) {KEY_##linux, SDL_SCANCODE_##sdl, SDLK_##sdl}
    PAIR(A, A), PAIR(B, B), PAIR(C, C), PAIR(D, D), PAIR(E, E), PAIR(F, F),
    PAIR(G, G), PAIR(H, H), PAIR(I, I), PAIR(J, J), PAIR(K, K), PAIR(L, L),
    PAIR(M, M), PAIR(N, N), PAIR(O, O), PAIR(P, P), PAIR(Q, Q), PAIR(R, R),
    PAIR(S, S), PAIR(T, T), PAIR(U, U), PAIR(V, V), PAIR(W, W), PAIR(X, X),
    PAIR(Y, Y), PAIR(Z, Z), PAIR(0, 0), PAIR(1, 1), PAIR(2, 2), PAIR(3, 3),
    PAIR(4, 4), PAIR(5, 5), PAIR(6, 6), PAIR(7, 7), PAIR(8, 8), PAIR(9, 9),
    PAIR(MINUS, MINUS), PAIR(EQUAL, EQUALS), PAIR(LEFTBRACE, LEFTBRACKET),
    PAIR(RIGHTBRACE, RIGHTBRACKET), PAIR(BACKSLASH, BACKSLASH),
    PAIR(SEMICOLON, SEMICOLON), PAIR(APOSTROPHE, APOSTROPHE), PAIR(GRAVE, GRAVE),
    PAIR(COMMA, COMMA), PAIR(DOT, PERIOD), PAIR(SLASH, SLASH),
    {KEY_102ND, SDL_SCANCODE_NONUSBACKSLASH, SDLK_BACKSLASH},
#undef PAIR
};
#define LAYOUT_COUNT (sizeof(layout_keys) / sizeof(layout_keys[0]))

void bongo_cat_linux_evdev_refresh_keymap(LinuxEvdevState *state) {
    char names[BONGO_CAT_INPUT_KEY_STATE_CAP][16] = {{0}};
    bool mapped[LAYOUT_COUNT] = {false};
    bool claimed[LAYOUT_COUNT] = {false};
    for (unsigned code = 0; code < BONGO_CAT_INPUT_KEY_STATE_CAP; ++code) {
        char buf[16];
        const char *name = bongo_cat_linux_key_name(code, buf);
        if (name) snprintf(names[code], sizeof(names[code]), "%s", name);
    }
    for (size_t i = 0; i < LAYOUT_COUNT; ++i) {
        SDL_Keycode key = SDL_GetKeyFromScancode(layout_keys[i].scan, SDL_KMOD_NONE, true);
        unsigned code = layout_keys[i].code;
        for (size_t j = 0; j < LAYOUT_COUNT; ++j) {
            if (key != layout_keys[j].key) continue;
            char buf[16];
            const char *name = bongo_cat_linux_key_name(layout_keys[j].code, buf);
            if (name) snprintf(names[code], sizeof(names[code]), "%s", name);
            mapped[i] = true;
            claimed[j] = true;
            break;
        }
    }
    for (size_t i = 0; i < LAYOUT_COUNT; ++i) {
        if (mapped[i]) continue;
        // Preserve physical names for accented/non-Latin keys unless another key claimed them.
        for (size_t j = 0; j < LAYOUT_COUNT; ++j) {
            if (claimed[j] && layout_keys[i].key == layout_keys[j].key) {
                names[layout_keys[i].code][0] = '\0';
                break;
            }
        }
    }
    SDL_LockMutex(state->mutex);
    memcpy(state->keymap, names, sizeof(names));
    SDL_UnlockMutex(state->mutex);
}

static const char *const buttons[] = {"Left", "Middle", "Right", "Back", "Forward"};
static const uint32_t flags[] = {SDL_BUTTON_LMASK, SDL_BUTTON_MMASK,
    SDL_BUTTON_RMASK, SDL_BUTTON_X1MASK, SDL_BUTTON_X2MASK};
#define BUTTON_COUNT (sizeof(flags) / sizeof(flags[0]))
static uint32_t button_flag(const char *name) {
    if (name) for (size_t i = 0; i < BUTTON_COUNT; ++i)
        if (strcmp(name, buttons[i]) == 0) return flags[i];
    return 0;
}

static void push_event(LinuxEvdevState *state, BongoCatInputKind kind,
    const char *name, bool down, bool recovered) {
    BongoCatInputEvent ev = {.kind = kind, .timestamp_ms = SDL_GetTicks(),
        .value = down ? 1.0f : 0.0f, .state_only = recovered};
    snprintf(ev.name, sizeof(ev.name), "%s", name);
    if (bongo_cat_input_push(state->platform->input, &ev)) {
        SDL_Event wake = {.type = state->platform->wake_event_type};
        SDL_PushEvent(&wake);
    }
}

void bongo_cat_linux_evdev_update_buttons(LinuxEvdevState *state) {
    uint32_t mask = button_flag(state->tap_release_button);
    for (size_t i = 0; i < state->device_count; ++i) mask |= state->devices[i].buttons;
    SDL_LockMutex(state->mutex);
    uint32_t changed = state->buttons_mask ^ mask;
    state->buttons_mask = mask;
    SDL_UnlockMutex(state->mutex);
    for (size_t i = 0; i < BUTTON_COUNT; ++i) {
        if (!(changed & flags[i])) continue;
        bool down = (mask & flags[i]) != 0;
        push_event(state, down ? BONGO_CAT_INPUT_MOUSE_DOWN : BONGO_CAT_INPUT_MOUSE_UP,
            buttons[i], down, false);
    }
}

void bongo_cat_linux_evdev_button(LinuxEvdevState *state, EvdevDevice *dev,
    const char *name, bool down) {
    uint32_t flag = button_flag(name);
    if (down) dev->buttons |= flag;
    else dev->buttons &= ~flag;
    bongo_cat_linux_evdev_update_buttons(state);
}

void bongo_cat_linux_evdev_key(LinuxEvdevState *state, EvdevDevice *dev,
    unsigned code, int32_t value, bool recovered) {
    if (value == 2) return;
    bool down = value != 0;
    const char *btn = bongo_cat_linux_mouse_button_name(code);
    if (btn) { bongo_cat_linux_evdev_button(state, dev, btn, down); return; }
    if (code >= BONGO_CAT_INPUT_KEY_STATE_CAP || dev->key_down[code] == down) return;
    dev->key_down[code] = down;
    bool any = false;
    for (size_t i = 0; i < state->device_count; ++i)
        any |= state->devices[i].key_down[code];
    if (!bongo_cat_input_edge(state->key_down, code, any)) return;
    char *name = state->pressed_names[code];
    if (any) {
        SDL_LockMutex(state->mutex);
        memcpy(name, state->keymap[code], 16);
        SDL_UnlockMutex(state->mutex);
    }
    // The two Meta keys, Enter/KP Enter, etc. can share a canonical name.
    bool other = false;
    for (unsigned i = 0; i < BONGO_CAT_INPUT_KEY_STATE_CAP; ++i)
        if (i != code && state->key_down[i] && strcmp(name, state->pressed_names[i]) == 0)
            other = true;
    if (*name && !other)
        push_event(state, any ? BONGO_CAT_INPUT_KEY_DOWN : BONGO_CAT_INPUT_KEY_UP,
            name, any, recovered);
    if (!any) name[0] = '\0';
}

void bongo_cat_linux_evdev_release(LinuxEvdevState *state, EvdevDevice *dev) {
    for (unsigned code = 0; code < BONGO_CAT_INPUT_KEY_STATE_CAP; ++code)
        if (dev->key_down[code]) bongo_cat_linux_evdev_key(state, dev, code, 0, true);
    dev->buttons = 0;
    bongo_cat_linux_evdev_update_buttons(state);
}

#define WORD_BITS (sizeof(unsigned long) * 8u)
#define KEY_WORDS ((KEY_MAX + WORD_BITS) / WORD_BITS)
static bool bit(const unsigned long *bits, unsigned code) {
    return (bits[code / WORD_BITS] >> (code % WORD_BITS)) & 1ul;
}
static int query(int fd, unsigned long request, void *arg) {
    int rc;
    do { rc = ioctl(fd, request, arg); } while (rc < 0 && errno == EINTR);
    return rc;
}

bool bongo_cat_linux_evdev_resync(LinuxEvdevState *state, EvdevDevice *dev, uint64_t now) {
    unsigned long keys[KEY_WORDS] = {0};
    struct input_absinfo ax = {0}, ay = {0};
    if (query(dev->fd, EVIOCGKEY(sizeof(keys)), keys) < 0) return false;
    if (dev->kind != EVDEV_KEYBOARD_REL &&
        (query(dev->fd, EVIOCGABS(ABS_X), &ax) < 0 ||
         query(dev->fd, EVIOCGABS(ABS_Y), &ay) < 0)) return false;
    for (unsigned code = 0; code < BONGO_CAT_INPUT_KEY_STATE_CAP; ++code)
        bongo_cat_linux_evdev_key(state, dev, code, bit(keys, code), true);
    uint32_t mask = 0;
    for (unsigned code = BTN_MOUSE; code <= BTN_TASK; ++code)
        if (bit(keys, code) && !(dev->kind == EVDEV_TOUCHPAD &&
            dev->touchpad.buttonpad && code == BTN_LEFT))
            mask |= button_flag(bongo_cat_linux_mouse_button_name(code));
    dev->rel_x = dev->rel_y = 0;
    dev->pad_frame = (BongoCatLinuxTouchpadFrame){0};
    if (dev->kind == EVDEV_TOUCHPAD) {
        BongoCatLinuxTouchpad *pad = &dev->touchpad;
        bool buttonpad = pad->buttonpad;
        bongo_cat_linux_touchpad_init(pad, ax.minimum, ax.maximum, ax.resolution, ax.value,
            ay.minimum, ay.maximum, ay.resolution, ay.value, buttonpad);
        const unsigned codes[] = {BTN_TOOL_FINGER, BTN_TOOL_DOUBLETAP,
            BTN_TOOL_TRIPLETAP, BTN_TOOL_QUADTAP, BTN_TOUCH};
        BongoCatLinuxTouchpadFrame ignore = {0};
        for (size_t i = 0; i < sizeof(codes) / sizeof(codes[0]); ++i)
            if (bit(keys, codes[i])) bongo_cat_linux_touchpad_key(pad, codes[i], 1, now, &ignore);
        // Never synthesize a tap for a gesture that crossed a lost frame.
        pad->travel = 14.0;
        if (buttonpad && bit(keys, BTN_LEFT)) {
            if (!dev->pad_click) dev->pad_click = pad->fingers == 2 ? "Right" :
                pad->fingers >= 3 ? "Middle" : "Left";
            pad->active_button = dev->pad_click;
            mask |= button_flag(dev->pad_click);
        } else dev->pad_click = NULL;
        pad->physical_down = mask != 0;
    } else if (dev->kind == EVDEV_ABSOLUTE) {
        dev->abs_x = ax.value; dev->abs_y = ay.value;
        dev->abs_dirty = true;
    }
    dev->buttons = mask;
    bongo_cat_linux_evdev_update_buttons(state);
    return true;
}
#endif
