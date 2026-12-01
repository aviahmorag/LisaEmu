/*
 * LisaEm - C to Swift Bridge Header
 * This is the public API that Swift code calls.
 */

#ifndef LISA_BRIDGE_H
#define LISA_BRIDGE_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Create the machine (with its boot ROM). Call before anything else. */
void emu_init(void);
void emu_destroy(void);

/* Mount a ProFile hard disk image (raw 532-byte blocks). */
bool emu_mount_profile(const char *path);

/* Power on: reset and boot the mounted disk. False when there is no disk
 * or it has no Lisa file system; the reason is printed on stderr. */
bool emu_reset(void);

/* Run one frame (1/60 second) of emulation. Returns cycles executed. */
int emu_run_frame(void);

/* The ARGB framebuffer (720 * 364 pixels), valid until the next frame. */
const uint32_t *emu_get_framebuffer(void);
int emu_screen_width(void);
int emu_screen_height(void);

void emu_key_down(int keycode);
void emu_key_up(int keycode);
void emu_mouse_move(int dx, int dy);
void emu_mouse_button(bool pressed);

bool emu_is_running(void);
void emu_set_running(bool running);

/* True once the CPU has stopped for good (a double bus fault). */
bool emu_is_halted(void);

/* CPU registers as text, for the debugger panel. */
void emu_get_cpu_state(char *buf, int bufsize);

#ifdef __cplusplus
}
#endif

#endif /* LISA_BRIDGE_H */
