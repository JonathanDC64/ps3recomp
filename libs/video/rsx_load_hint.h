/*
 * ps3recomp - the title's loading screen, as the port sees it
 *
 * A port that knows when its title shows a loading screen (from the guest's state: Demon's Souls' port sees the
 * screen's dialog drawn) says so at each of the screen's draws. The renderer makes the memory a load's first frames
 * take while the screen shows, so those frames do not wait for it (rsxc_texture.inc, RSX_LOAD_AHEAD). A port that
 * never calls it changes nothing. One copy for every route: the core is built once per backend, and each instance
 * reads it here.
 */
#ifndef PS3RECOMP_RSX_LOAD_HINT_H
#define PS3RECOMP_RSX_LOAD_HINT_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* The loading screen was drawn. Any thread. */
void rsx_load_hint_screen(void);

/* For the renderer: how many times it was (0: never). */
uint32_t rsx_load_hint_count(void);

#ifdef __cplusplus
}
#endif

#endif
