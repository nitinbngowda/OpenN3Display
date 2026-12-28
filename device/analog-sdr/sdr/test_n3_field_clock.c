/* SPDX-License-Identifier: GPL-3.0-or-later */
/* n3_field_clock.h: the end of a field by the sample clock, for arrivals as the radio sends them. */
#include <stdio.h>
#include <stdlib.h>
#include "n3_field_clock.h"
#define FS 15360000u
#define FIELD 256256u                        /* samples; 16683 us */
static int bad;
#define CHECK(c) do { if (!(c)) { bad = 1; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)
static int64_t gap(uint64_t a, uint64_t b) { return llabs((int64_t)(a - b)); }

int main(void)
{
    n3_field_clock c = { 0 };
    uint64_t pos = 1000000, last = 0;
    int64_t worst = 0;
    double sum = 0;
    int n = 0;
    srand(1);
    /* a clock 20 ppm off, blocks of up to 1.07 ms, one field in 100 another 0.8 ms late */
    for (int i = 0; i < 20000; i++) {
        const uint32_t len = i & 1 ? FIELD - 512 : FIELD + 496;
        pos += len;
        const double due = 5e9 + (double)pos / 15.36 * (1 + 20e-6);
        const uint64_t e = n3_field_end(&c, pos, (uint64_t)(due + rand() % 1067 + (rand() % 100 == 0 ? 800 : 0)), FS);
        if (i > 64) {
            const int64_t d = llabs((int64_t)(e - last) - (int64_t)(len / 15.36));
            if (d > worst) worst = d;
            sum += (double)e - due;
            n++;
        }
        last = e;
    }
    printf("worst step %lld us, mean after due %.0f us\n", (long long)worst, sum / n);
    CHECK(worst < 40);
    CHECK(sum / n > 500 && sum / n < 580);
    /* one field 3 ms late is said to be late, and the next one is on the clock again */
    uint64_t due = last + 16683;
    pos += FIELD;
    CHECK(n3_field_end(&c, pos, due + 3000, FS) == due + 3000);
    pos += FIELD; due += 16683;
    CHECK(gap(n3_field_end(&c, pos, due, FS), due) < 40);
    /* the stream moves by 5 ms for good: followed from the first field on */
    for (int i = 0; i < 3; i++) {
        pos += FIELD; due += 16683;
        CHECK(gap(n3_field_end(&c, pos, due + 5000, FS), due + 5000) < 60);
    }
    /* a block 1.2 ms early: the stamp stays close to it */
    pos += FIELD; due += 16683;
    CHECK(n3_field_end(&c, pos, due + 5000 - 1200, FS) == due + 5000 - 1200 + N3_FC_EARLY_US);
    /* no arrival time, a stream that began again, a long pause */
    CHECK(n3_field_end(&c, pos, 0, FS) == 0);
    CHECK(n3_field_end(&c, 5000, 77, FS) == 77);
    CHECK(n3_field_end(&c, 5000 + 40000000, 9000000, FS) == 9000000);
    puts(bad ? "field clock: FAILED" : "field clock: ALL PASS");
    return bad;
}
