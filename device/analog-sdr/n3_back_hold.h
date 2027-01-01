/* SPDX-License-Identifier: GPL-3.0-or-later */
/* n3_back_hold.h: "is BACK being held?" for the Start in Analog skip.
 *
 * At a cold boot that would start Analog again, the supervisor runs `n3_analog_disp --back-held <ms>` first. Holding
 * BACK while the goggles start boots DJI's picture once instead. A tap does not count: BACK must read as down at
 * every sample for hold_ms. The key state comes from EVIOCGKEY, so a key pressed before this runs still counts as
 * long as it is still down.
 *
 * Exit codes of the mode: 0 = held (skip), 1 = not held, 2 = no input device could be opened or read. */
#ifndef N3_BACK_HOLD_H
#define N3_BACK_HOLD_H

#include <stdio.h>

#define BACK_HOLD_STEP_MS 100
#define BACK_HOLD_MS      600   /* longer than a tap */

/* down(ctx) returns 1 = BACK down, 0 = up, -1 = cannot read. sleep_ms waits.
 * Samples for up to window_ms. Returns 0 once BACK has read as down for hold_ms in a row, 1 if it never did,
 * 2 if no sample could be read at all. */
static int n3_back_hold_wait(int (*down)(void *), void *ctx, void (*sleep_ms)(int), int window_ms, int hold_ms)
{
    int run = 0, read_any = 0;
    if (window_ms < 0) window_ms = 0;
    if (window_ms > 60000) window_ms = 60000;   /* by hand only: the supervisor asks for at most 15 s */
    for (int t = 0; ; t += BACK_HOLD_STEP_MS) {
        int d = down(ctx);
        if (d >= 0)
            read_any = 1;
        if (d == 1) {
            if (run >= hold_ms)
                return 0;
            run += BACK_HOLD_STEP_MS;
        } else {
            run = 0;
        }
        if (t + BACK_HOLD_STEP_MS > window_ms)
            break;
        sleep_ms(BACK_HOLD_STEP_MS);
    }
    return read_any ? 1 : 2;
}

#ifndef N3_BACK_HOLD_NO_DEVICE
#include <fcntl.h>
#include <linux/input.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* BACK (KEY_BACK or KEY_ESC, as n3_menu.h maps them) is down on any of event0..3. Read-only: the one ioctl asks the
 * input core for its key-state bits and changes nothing. */
static int back_down_now(void *ctx)
{
    (void)ctx;
    int opened = 0;
    for (int i = 0; i < 4; i++) {
        char path[32];
        snprintf(path, sizeof path, "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        unsigned char keys[KEY_MAX / 8 + 1];
        memset(keys, 0, sizeof keys);
        int ok = ioctl(fd, EVIOCGKEY(sizeof keys), keys) >= 0;
        close(fd);
        if (!ok)
            continue;
        opened = 1;
        if ((keys[KEY_BACK / 8] >> (KEY_BACK % 8)) & 1 || (keys[KEY_ESC / 8] >> (KEY_ESC % 8)) & 1)
            return 1;
    }
    return opened ? 0 : -1;
}

static void back_sleep_ms(int ms) { usleep((useconds_t)ms * 1000u); }
#endif

#endif
