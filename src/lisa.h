/*
 * LisaEm - Apple Lisa Emulator
 * Main machine state and integration
 */

#ifndef LISA_H
#define LISA_H

#include "m68k.h"
#include "lisa_mmu.h"
#include "via6522.h"
#include "profile.h"
#include "floppy.h"
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* Lisa CPU clock: ~5 MHz (actually 7.8336 / 2 = 3.9168 MHz for early Lisa,
   5 MHz for Lisa 2) */
#define LISA_CPU_CLOCK      5000000
#define LISA_FRAME_RATE     60
#define LISA_CYCLES_PER_FRAME (LISA_CPU_CLOCK / LISA_FRAME_RATE)

/* COPS keyboard/mouse controller */
#define COPS_QUEUE_SIZE  64

typedef struct {
    uint8_t queue[COPS_QUEUE_SIZE];
    int     head, tail, count;
} cops_queue_t;

/* Main Lisa machine state */
typedef struct {
    m68k_t       cpu;
    lisa_mem_t   mem;
    via6522_t    via1;    /* Parallel / ProFile */
    via6522_t    via2;    /* Keyboard / COPS */

    /* COPS (keyboard/mouse controller) */
    cops_queue_t cops_rx;  /* Data from COPS to CPU */
    int          cops_crdy_count; /* Port B reads since last command (for CRDY toggle) */
    int          mouse_x, mouse_y;
    bool         mouse_button;

    /* Keyboard state */
    bool         keys_down[128];

    /* Storage */
    profile_t      prof;        /* Owns the mounted image's bytes */
    fdc_t          fdc;         /* Floppy controller; the drive is always empty */

    /* IRQ management */
    int          irq_via1;
    int          irq_via2;
    int          irq_vretrace;
    int          irq_floppy;    /* FDIR, level 1 */

    /* CPU cycle count when the current vertical retrace began. 32-bit to
     * match cpu.total_cycles, so elapsed-time math survives its wraparound. */
    uint32_t     vretrace_start_cycle;

    /* Display state - pixel buffer for rendering */
    uint32_t     framebuffer[LISA_SCREEN_WIDTH * LISA_SCREEN_HEIGHT];
    bool         display_dirty;

    /* Timing */
    int          frame_cycles;  /* Cycles accumulated in current frame */
    uint64_t     total_frames;

    /* Machine state */
    bool         running;
    bool         power_on;
} lisa_t;

/* Public API */

/* Also installs the generated boot ROM. */
void lisa_init(lisa_t *lisa);
void lisa_destroy(lisa_t *lisa);

/* Power-on reset. False (with a message on stderr) when there is no disk
 * image to boot or it holds no Lisa file system. */
bool lisa_reset(lisa_t *lisa);

/* Mount a ProFile hard disk image (532-byte blocks). The machine keeps its
 * own copy; the file is not written back. */
bool lisa_mount_profile(lisa_t *lisa, const char *path);

/* Run one frame (1/60 second). Returns the CPU cycles executed. */
int lisa_run_frame(lisa_t *lisa);

void lisa_key_down(lisa_t *lisa, int keycode);
void lisa_key_up(lisa_t *lisa, int keycode);
void lisa_mouse_move(lisa_t *lisa, int dx, int dy);
void lisa_mouse_button(lisa_t *lisa, bool pressed);

/* The display as 720x364 ARGB pixels. */
const uint32_t *lisa_get_framebuffer(lisa_t *lisa);
int lisa_get_screen_width(void);
int lisa_get_screen_height(void);

#endif /* LISA_H */
