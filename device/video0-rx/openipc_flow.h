/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Input timing and channel confirmation, independent of the display and USB. */
#ifndef N3_OPENIPC_FLOW_H
#define N3_OPENIPC_FLOW_H
#include <stdint.h>

typedef enum { OB_NONE, OB_TAP, OB_HOLD } openipc_back_action;

static int openipc_back_held(uint64_t down, uint64_t now, uint64_t hold_us)
{
    return down && now - down >= hold_us;
}

static openipc_back_action openipc_back_event(uint64_t *down, int value, uint64_t now, uint64_t hold_us)
{
    if (value == 1 && !*down) *down = now;
    if (value != 0 || !*down) return OB_NONE;
    const int held = openipc_back_held(*down, now, hold_us);
    *down = 0;
    return held ? OB_HOLD : OB_TAP;
}

#define OPENIPC_RETUNE_US 4000000ULL
typedef struct {
    int target;                 /* 0: no request pending */
    uint64_t deadline, first_match;
} openipc_retune;
typedef enum { OT_WAIT, OT_CONFIRMED, OT_TIMEOUT } openipc_retune_result;

/* WFB publishes once a second, and can report the new channel just before the
 * hardware retune finishes. Require two different snapshots, not two reads of
 * the same file. Confirmation does not depend on a transmitter being present. */
static openipc_retune_result openipc_retune_poll(openipc_retune *t, int reported,
                                                 uint64_t sample, uint64_t now)
{
    if (!t->target) return OT_WAIT;
    if (!sample || reported != t->target) t->first_match = 0;
    else if (!t->first_match) t->first_match = sample;
    else if (sample != t->first_match) return OT_CONFIRMED;
    return now >= t->deadline ? OT_TIMEOUT : OT_WAIT;
}
#endif
