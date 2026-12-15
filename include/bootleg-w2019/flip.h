/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Bootleg SM-W2019 flip state.
 *
 * Two DSI panels hang off one DSI host behind a lane mux, and the hall sensor
 * on the hinge decides which one is in use. State 0 is panel A (outer screen,
 * flip closed), state 1 is panel B (inner screen, flip open). The touch panels
 * follow the same state.
 */
#ifndef _BOOTLEG_W2019_FLIP_H
#define _BOOTLEG_W2019_FLIP_H

#include <linux/notifier.h>

#define W2019_FLIP_PANEL_A	0	/* outer screen, flip closed */
#define W2019_FLIP_PANEL_B	1	/* inner screen, flip open */

/*
 * Notifier events, data is the state as (void *)(long).
 * PREPARE: about to switch away from the given state; stop touch input.
 * DONE: the display now shows the given state; select that touch panel.
 */
#define W2019_FLIP_EVENT_PREPARE	1
#define W2019_FLIP_EVENT_DONE		2

#if IS_ENABLED(CONFIG_BOOTLEG_W2019_FLIP)
int w2019_flip_register_client(struct notifier_block *nb);
int w2019_flip_unregister_client(struct notifier_block *nb);
/* Current state, or -EPROBE_DEFER until the flip driver has probed. */
int w2019_flip_get_state(void);
#else
static inline int w2019_flip_register_client(struct notifier_block *nb)
{
	return 0;
}
static inline int w2019_flip_unregister_client(struct notifier_block *nb)
{
	return 0;
}
static inline int w2019_flip_get_state(void)
{
	return W2019_FLIP_PANEL_A;
}
#endif

#endif /* _BOOTLEG_W2019_FLIP_H */
