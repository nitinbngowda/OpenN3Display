/* SPDX-License-Identifier: GPL-3.0-or-later */
/* When a field ended, by the sample clock.
 *
 * The samples arrive in blocks of up to 1.07 ms, sent on a 1 ms tick of the radio: the arrival of a field's last sample
 * varies by +-0.9 ms, now and then 1.4, while the fields themselves are 16683 +-32 us of samples apart. The radio's
 * clock and ours differ by a few ppm, so the mean arrival over about a second says when that sample was due. An
 * arrival far from it is passed on as it is, and a second one in a row starts the clock again: a real delay stays
 * visible. The mean of the stamps does not move. A block that comes early must not leave a field ready before its own
 * end, so the stamp is N3_FC_EARLY_US after the arrival at most. */
#ifndef N3_FIELD_CLOCK_H
#define N3_FIELD_CLOCK_H
#include <stdint.h>

#define N3_FC_FIELDS 64             /* fields in the mean */
#define N3_FC_LATE_US 2000
#define N3_FC_EARLY_US 700          /* the last strip alone takes longer: 758 at least in 17800 fields */

typedef struct { uint64_t pos, end; int64_t frac; uint32_t n, off; } n3_field_clock;   /* end + frac / 65536 us at sample pos */

/* pos: the field's last sample in the stream; arrived: when it came, us. fs: samples a second. Returns the end of the field. */
static inline uint64_t n3_field_end(n3_field_clock *c, uint64_t pos, uint64_t arrived, uint32_t fs)
{
    if (!arrived) return 0;
    if (c->n && pos > c->pos && pos - c->pos < fs) {
        const uint64_t us16 = (pos - c->pos) * 1000000ull * 65536ull / fs;   /* below 2^60 */
        const int64_t f = c->frac + (int64_t)us16;
        const uint64_t due = c->end + (uint64_t)(f >> 16);
        const int64_t d = (int64_t)(arrived - due);
        if (d <= N3_FC_LATE_US && d >= -N3_FC_LATE_US) {
            if (c->n < N3_FC_FIELDS) c->n++;
            const int64_t g = (f & 65535) + d * 65536 / (int64_t)c->n;
            c->pos = pos;
            c->frac = g & 65535;
            c->end = due + (uint64_t)(g >> 16);
            c->off = 0;
            return c->end < arrived + N3_FC_EARLY_US ? c->end : arrived + N3_FC_EARLY_US;
        }
        if (!c->off) { c->off = 1; return arrived; }     /* the clock stays where it was */
    }
    *c = (n3_field_clock){ pos, arrived, 0, 1, 0 };
    return arrived;
}
#endif
