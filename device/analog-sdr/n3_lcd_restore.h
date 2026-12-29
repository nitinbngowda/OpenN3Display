/* SPDX-License-Identifier: GPL-3.0-or-later */
/* 60 Hz for the LCD when the renderer and its watcher (n3_lcd_phase.h) were both killed: n3_analog_disp --lcd-restore, which
 * n3_analog_launcher.sh runs after a session, before DJI's UI starts. The driver does not know of a change made in the
 * controller, so nobody else would notice.
 *
 * Only one program may write the display's registers. The renderer holds a lock from its start, and the watcher it forks
 * holds the same one: it is free only when both have ended, however they ended, also for a caller that may not see them.
 * After a normal session this reads the timing and writes nothing. An output that is off counts as a fault, whoever turned it off. */
#ifndef N3_LCD_RESTORE_H
#define N3_LCD_RESTORE_H
#include <errno.h>
#include <sys/file.h>
#include "n3_lcd_phase.h"

#ifndef N3_LCD_LOCK_PATH
#define N3_LCD_LOCK_PATH "/data/local/tmp/odji/lcd_watch.lock"
#endif
#define N3_LCD_LOCK_TRIES 50 /* 20 ms each */
#define N3_LCD_RESTORE_LOG "LCDPHASE lcd-restore-v1: " /* the launcher looks for this name in the binary */

/* 0 when another program holds the lock. Kept until this process and its forks end. */
static int n3_lcd_lock_file(int how)
{
    static int fd = -1;
    if (fd < 0) fd = open(N3_LCD_LOCK_PATH, O_RDONLY | O_CREAT | O_CLOEXEC, 0644);
    return flock(fd, how | LOCK_NB) == 0 || errno != EWOULDBLOCK;
}

/* The driver turns the output off and on again, whatever state it is in. */
static int n3_lcd_restore_by_driver(int fd, n3_lcd_req *stock)
{
    const int rc = ioctl(fd, 0xc4204423UL, stock);
    usleep(60000);
    if (!n3_regs_lcdc) (void)n3_regs_open();
    if (n3_regs_lcdc) n3_regs_error_irq(0); /* the driver may have turned it on again */
    return rc == 0 && (n3_regs_lcdc ? n3_regs_now() == 0 : n3_lcd_driver_has(fd, stock));
}

/* 1: the LCD runs at 60 Hz. */
static int n3_lcd_restore(void)
{
    n3_lcd_req stock, tuned;
    n3_lcd_timings(&stock, &tuned);
    const int fd = open("/dev/dji_display", O_RDWR | O_CLOEXEC);
    const int mem = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
    if (mem >= 0) close(mem);
    const int believes = n3_lcd_driver_has(fd, &stock); /* the driver, whatever the controller does */
    int done;
    if (n3_regs_open()) {
        done = n3_regs_now() == 0;
        if (done && n3_regs_get(n3_regs_dsi, N3_DSI_ERROR_IRQ) & N3_DSI_UNDERFLOW) return 1;
        n3_regs_error_irq(0);
        done = done ? n3_regs_link_well() : believes && n3_regs_set(0);
    } else {
        /* Without /dev/mem only the driver changed anything, and it knows. With it, the output is off or the timing unknown,
         * and the driver would still say 60 Hz. */
        done = mem < 0 && believes;
        if (done) return 1;
    }
    if (!done) done = n3_lcd_restore_by_driver(fd, &stock);
    if (n3_regs_lcdc) { /* as at the watcher's end: nobody looks at the link from now on */
        for (int i = 0; i < 3; ++i) {
            usleep(17000);
            (void)n3_regs_link_well();
            (void)n3_regs_link_slips(2);
        }
        if (!n3_regs_link_fails()) n3_regs_error_irq(1);
        else fprintf(stderr, N3_LCD_RESTORE_LOG "the panel's link still fails: its error interrupt stays off\n");
    }
    fprintf(stderr, N3_LCD_RESTORE_LOG "%s\n", done ? "restored 60 Hz after a killed session" : "restore failed");
    return done;
}

/* The first call in main(). -1: a normal start. Else the exit code: 0 the LCD runs at 60 Hz, 1 it could not be restored,
 * 2 a renderer or its watcher still runs, nothing was touched. */
static int n3_lcd_restore_main(int argc, char **argv)
{
    int asked = 0;
    for (int i = 1; i < argc; ++i) asked |= !strcmp(argv[i], "--lcd-restore");
    if (!asked) {
        /* Not the recorders (--avc, --djirec): they touch no display register, and may still close its file after the renderer's end. */
        if (argc < 2 || (strncmp(argv[1], "--avc", 5) && strncmp(argv[1], "--djirec", 8))) (void)n3_lcd_lock_file(LOCK_SH);
        return -1;
    }
    prctl(PR_SET_NAME, "n3_lcd_restore", 0, 0, 0); /* one that hangs must not pass for a renderer */
    for (int i = 0; !n3_lcd_lock_file(LOCK_EX); ++i) {
        if (i == N3_LCD_LOCK_TRIES) {
            fprintf(stderr, N3_LCD_RESTORE_LOG "a renderer or its watcher still runs\n");
            return 2;
        }
        usleep(20000);
    }
    if (!n3_lcd_restore()) return 1;
    (void)unlink(N3_LCD_DELAY_PATH); /* a delayed restart that was cut short: put right just now */
    return 0;
}
#endif
