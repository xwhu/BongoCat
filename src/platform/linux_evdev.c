#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "linux_evdev_internal.h"

#ifdef __linux__
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <unistd.h>

static void move_cursor(LinuxEvdevState *state, double dx, double dy,
    bool absolute, double norm_x, double norm_y) {
    SDL_LockMutex(state->mutex);
    double max_x = state->bounds_x + (state->bounds_w > 1 ? state->bounds_w - 1 : 0);
    double max_y = state->bounds_y + (state->bounds_h > 1 ? state->bounds_h - 1 : 0);
    if (absolute) {
        state->cursor_x = state->bounds_x + norm_x * (max_x - state->bounds_x);
        state->cursor_y = state->bounds_y + norm_y * (max_y - state->bounds_y);
    } else {
        state->cursor_x += dx; state->cursor_y += dy;
        state->rel_dx += dx; state->rel_dy += dy;
    }
    state->cursor_x = SDL_clamp(state->cursor_x, (double)state->bounds_x, max_x);
    state->cursor_y = SDL_clamp(state->cursor_y, (double)state->bounds_y, max_y);
    double cx = state->cursor_x, cy = state->cursor_y;
    SDL_UnlockMutex(state->mutex);
    if (bongo_cat_input_mouse(state->platform->input, cx, cy)) {
        SDL_Event wake = {.type = state->platform->wake_event_type};
        SDL_PushEvent(&wake);
    }
}

static bool handle_device_event(LinuxEvdevState *state, EvdevDevice *dev,
    const struct input_event *ev, uint64_t now_ms) {
    if (ev->type == EV_SYN && ev->code == SYN_DROPPED) {
        dev->sync_lost = true;
        dev->rel_x = dev->rel_y = 0;
        dev->abs_dirty = false;
        dev->pad_frame = (BongoCatLinuxTouchpadFrame){0};
        return true;
    }
    if (dev->sync_lost) {
        if (ev->type != EV_SYN || ev->code != SYN_REPORT) return true;
        if (!bongo_cat_linux_evdev_resync(state, dev, now_ms)) return false;
        dev->sync_lost = false;
        // Do not interpret the recovery boundary as a touch gesture.
        if (dev->kind == EVDEV_TOUCHPAD) return true;
    }
    if (dev->kind == EVDEV_TOUCHPAD) {
        if (ev->type == EV_KEY && ev->code < BONGO_CAT_INPUT_KEY_STATE_CAP)
            bongo_cat_linux_evdev_key(state, dev, ev->code, ev->value, false);
        else if (ev->type == EV_KEY) bongo_cat_linux_touchpad_key(&dev->touchpad,
            ev->code, ev->value, now_ms, &dev->pad_frame);
        else if (ev->type == EV_ABS) bongo_cat_linux_touchpad_abs(&dev->touchpad,
            ev->code, ev->value);
        else if (ev->type == EV_SYN && ev->code == SYN_REPORT) {
            bongo_cat_linux_touchpad_syn(&dev->touchpad, &dev->pad_frame);
            if (dev->pad_frame.button_down) bongo_cat_linux_evdev_button(state, dev, dev->pad_frame.button_down, true);
            if (dev->pad_frame.button_up) bongo_cat_linux_evdev_button(state, dev, dev->pad_frame.button_up, false);
            if (dev->pad_frame.tap_button) {
                state->tap_release_button = NULL;
                bongo_cat_linux_evdev_update_buttons(state);
                state->tap_release_button = dev->pad_frame.tap_button;
                bongo_cat_linux_evdev_update_buttons(state);
                state->tap_release_due_ms = now_ms + 65;
            }
            if (dev->pad_frame.dx != 0.0 || dev->pad_frame.dy != 0.0)
                move_cursor(state, dev->pad_frame.dx, dev->pad_frame.dy, false, 0.0, 0.0);
            dev->pad_click = dev->touchpad.active_button;
            dev->pad_frame = (BongoCatLinuxTouchpadFrame){0};
        }
        return true;
    }
    if (ev->type == EV_KEY) bongo_cat_linux_evdev_key(state, dev, ev->code, ev->value, false);
    else if (ev->type == EV_REL && ev->code == REL_X) dev->rel_x += ev->value;
    else if (ev->type == EV_REL && ev->code == REL_Y) dev->rel_y += ev->value;
    else if (dev->kind == EVDEV_ABSOLUTE && ev->type == EV_ABS && ev->code == ABS_X) {
        dev->abs_x = ev->value; dev->abs_dirty = true;
    } else if (dev->kind == EVDEV_ABSOLUTE && ev->type == EV_ABS && ev->code == ABS_Y) {
        dev->abs_y = ev->value; dev->abs_dirty = true;
    } else if (ev->type == EV_SYN && ev->code == SYN_REPORT) {
        if (dev->rel_x || dev->rel_y) {
            move_cursor(state, dev->rel_x, dev->rel_y, false, 0.0, 0.0);
            dev->rel_x = dev->rel_y = 0;
        }
        if (dev->kind == EVDEV_ABSOLUTE && dev->abs_dirty) {
            double nx = (double)(dev->abs_x - dev->min_x) / (double)(dev->max_x - dev->min_x);
            double ny = (double)(dev->abs_y - dev->min_y) / (double)(dev->max_y - dev->min_y);
            move_cursor(state, 0.0, 0.0, true, SDL_clamp(nx, 0.0, 1.0), SDL_clamp(ny, 0.0, 1.0));
            dev->abs_dirty = false;
        }
    }
    return true;
}

static int SDLCALL evdev_thread(void *userdata) {
    LinuxEvdevState *state = userdata;
    while (atomic_load(&state->running)) {
        uint64_t now = SDL_GetTicks();
        if (state->tap_release_button && now >= state->tap_release_due_ms) {
            state->tap_release_button = NULL;
            bongo_cat_linux_evdev_update_buttons(state);
        }
        struct pollfd fds[EVDEV_MAX_DEVICES + 2];
        nfds_t nfds = 0;
        fds[nfds++] = (struct pollfd){.fd = state->wake_pipe[0], .events = POLLIN};
        if (state->inotify_fd >= 0)
            fds[nfds++] = (struct pollfd){.fd = state->inotify_fd, .events = POLLIN};
        size_t base = nfds;
        for (size_t i = 0; i < state->device_count; ++i)
            fds[nfds++] = (struct pollfd){.fd = state->devices[i].fd, .events = POLLIN};
        int timeout = state->tap_release_button ? (int)(state->tap_release_due_ms - now) : -1;
        if (poll(fds, nfds, timeout) <= 0) continue;
        if (fds[0].revents & POLLIN) break;
        bool rescan = state->inotify_fd >= 0 && (fds[1].revents & POLLIN);
        if (rescan) {
            char discard[256];
            while (read(state->inotify_fd, discard, sizeof(discard)) > 0) {}
        }
        now = SDL_GetTicks();
        for (size_t i = 0; i < state->device_count; ) {
            short rev = fds[base + i].revents;
            if (rev & POLLIN) {
                struct input_event events[32];
                ssize_t n;
                while ((n = read(state->devices[i].fd, events, sizeof(events))) > 0) {
                    for (size_t j = 0; j < (size_t)n / sizeof(events[0]); ++j) {
                        if (!handle_device_event(state, &state->devices[i], &events[j], now)) {
                            rev |= POLLERR;
                            break;
                        }
                    }
                    if (rev & POLLERR) break;
                }
                if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) rev |= POLLERR;
            }
            if (rev & (POLLERR | POLLHUP | POLLNVAL)) {
                bongo_cat_linux_evdev_release(state, &state->devices[i]);
                close(state->devices[i].fd);
                state->devices[i] = state->devices[--state->device_count];
                fds[base + i] = fds[base + state->device_count];
                rescan = true;
            } else ++i;
        }
        if (rescan) bongo_cat_linux_evdev_scan(state->devices, &state->device_count, NULL);
    }
    return 0;
}

static bool SDLCALL keymap_event_watch(void *userdata, SDL_Event *event) {
    if (event && event->type == SDL_EVENT_KEYMAP_CHANGED)
        atomic_store_explicit(&((LinuxEvdevState *)userdata)->keymap_dirty,
            true, memory_order_release);
    return true;
}

LinuxEvdevState *bongo_cat_linux_evdev_start(BongoCatPlatform *platform,
    bool *permission_denied, BongoCatError *error) {
    bool denied = false;
    if (permission_denied) *permission_denied = false;
    LinuxEvdevState *state = calloc(1, sizeof(*state));
    if (!state) return NULL;
    state->platform = platform;
    state->wake_pipe[0] = state->wake_pipe[1] = state->inotify_fd = -1;
    state->mutex = SDL_CreateMutex();
    if (!state->mutex || pipe(state->wake_pipe) != 0) {
        bongo_cat_linux_evdev_stop(state);
        return NULL;
    }
    for (int i = 0; i < 2; ++i) {
        fcntl(state->wake_pipe[i], F_SETFL, O_NONBLOCK);
        fcntl(state->wake_pipe[i], F_SETFD, FD_CLOEXEC);
    }
    state->inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (state->inotify_fd >= 0)
        inotify_add_watch(state->inotify_fd, "/dev/input", IN_CREATE | IN_ATTRIB | IN_MOVED_TO);
    if (!bongo_cat_linux_evdev_scan(state->devices, &state->device_count, &denied)) {
        if (permission_denied) *permission_denied = denied;
        bongo_cat_error_set(error, BONGO_CAT_ERROR_PLATFORM, denied ?
            "Cannot read /dev/input/event* (run: sudo usermod -aG input $USER and re-login)" :
            "No usable /dev/input/event* input devices found");
        bongo_cat_linux_evdev_stop(state);
        return NULL;
    }
    bongo_cat_linux_desktop_bounds(&state->bounds_x, &state->bounds_y,
        &state->bounds_w, &state->bounds_h);
    float gx = 0.0f, gy = 0.0f;
    SDL_GetGlobalMouseState(&gx, &gy);
    state->last_sdl_x = gx;
    state->last_sdl_y = gy;
    state->sdl_anchor_ready = state->rel_rebase = true;
    bool in_bounds = (gx != 0.0f || gy != 0.0f) && gx >= state->bounds_x &&
        gx < state->bounds_x + state->bounds_w && gy >= state->bounds_y &&
        gy < state->bounds_y + state->bounds_h;
    state->cursor_x = in_bounds ? gx : state->bounds_x + state->bounds_w * 0.5;
    state->cursor_y = in_bounds ? gy : state->bounds_y + state->bounds_h * 0.5;
    atomic_init(&state->keymap_dirty, false);
    state->keymap_watch_added = SDL_AddEventWatch(keymap_event_watch, state);
    bongo_cat_linux_evdev_refresh_keymap(state);
    atomic_init(&state->running, true);
    state->thread = SDL_CreateThread(evdev_thread, "bongo-cat-evdev-input", state);
    if (!state->thread) {
        bongo_cat_error_set(error, BONGO_CAT_ERROR_PLATFORM, "Cannot start evdev input thread");
        bongo_cat_linux_evdev_stop(state);
        return NULL;
    }
    return state;
}

void bongo_cat_linux_evdev_stop(LinuxEvdevState *state) {
    if (!state) return;
    if (state->keymap_watch_added) {
        SDL_RemoveEventWatch(keymap_event_watch, state);
        state->keymap_watch_added = false;
    }
    atomic_store(&state->running, false);
    if (state->wake_pipe[1] >= 0 && write(state->wake_pipe[1], "", 1) < 0) {}
    if (state->thread) SDL_WaitThread(state->thread, NULL);
    for (size_t i = 0; i < state->device_count; ++i) close(state->devices[i].fd);
    if (state->inotify_fd >= 0) close(state->inotify_fd);
    for (int i = 0; i < 2; ++i)
        if (state->wake_pipe[i] >= 0) close(state->wake_pipe[i]);
    if (state->mutex) SDL_DestroyMutex(state->mutex);
    free(state);
}

bool bongo_cat_linux_evdev_global_mouse(LinuxEvdevState *state,
    SDL_Window *window, double *x, double *y, uint32_t *buttons) {
    if (!state) return false;
    if (!state->keymap_watch_added ||
        atomic_exchange_explicit(&state->keymap_dirty, false, memory_order_acquire))
        bongo_cat_linux_evdev_refresh_keymap(state);
    int bx, by, bw, bh;
    bongo_cat_linux_desktop_bounds(&bx, &by, &bw, &bh);
    float gx = 0.0f, gy = 0.0f;
    uint32_t sdl_buttons = SDL_GetGlobalMouseState(&gx, &gy);
    SDL_LockMutex(state->mutex);
    state->bounds_x = bx;
    state->bounds_y = by;
    state->bounds_w = bw;
    state->bounds_h = bh;
    if (!state->sdl_anchor_ready || gx != state->last_sdl_x || gy != state->last_sdl_y) {
        state->last_sdl_x = gx;
        state->last_sdl_y = gy;
        state->sdl_anchor_ready = true;
        if (gx >= bx && gx < bx + bw && gy >= by && gy < by + bh) {
            state->cursor_x = gx;
            state->cursor_y = gy;
        }
    }
    if (x) *x = state->cursor_x;
    if (y) *y = state->cursor_y;
    if (buttons) {
        *buttons = state->buttons_mask;
        if (window && SDL_GetMouseFocus() == window) *buttons |= sdl_buttons;
    }
    SDL_UnlockMutex(state->mutex);
    return true;
}
#endif
