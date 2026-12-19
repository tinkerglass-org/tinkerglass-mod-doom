/* Head-look inputs written by the tinkerglass backend and read by the engine.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef DG_LOOK_H
#define DG_LOOK_H

/* 1: yaw/pitch aim the view. 0: the stick turns and walks. */
extern int dg_look_head;
/* Degrees relative to the last recenter. Positive yaw looks right. */
extern float dg_yaw_delta;
/* Degrees, gravity-referenced. Positive pitch looks up. */
extern float dg_pitch_deg;
/* Next tic copies the current player angle into dg_yaw_base. */
extern int dg_recenter;
extern unsigned dg_yaw_base;
extern int dg_yaw_base_valid;
/* Set to 1 on a double tap of Back; P_MovePlayer() consumes it when on the ground. */
extern int dg_jump_req;

/* Reads the head, controller and buttons. Called every 60 Hz frame, between 35 Hz tics. */
void DG_PollHeadLook(void);

/* Forget the Back double-tap in progress, and ignore Back presses that happened before now.
 * Called when a level loads and when its melt wipe ends, which polls no keys. */
void DG_JumpGate(void);

#endif
