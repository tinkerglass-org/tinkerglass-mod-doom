/* Head-look and stereoscopic 3D inputs shared between the tinkerglass backend
 * and the Doom engine.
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
/* A message for the player's HUD line (e.g. "Recentered"); the next tic shows it and clears this. */
extern const char *dg_message;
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

/* Stereoscopic 3D state. */
/* 1: render left/right eyes in 3D mode. 0: mono 2D (default). */
extern int dg_stereo_enabled;
/* Current render pass eye: -1 = left, 0 = mono/center, +1 = right. */
extern int dg_stereo_eye;
/* Interpupillary distance slider (1..10, default 4 => ~68 mm human IPD). */
extern int dg_stereo_ipd;
/* 1: swap VOP0/VOP1 eye routing (fixes pseudoscopic output if VOP0 is right eye). */
extern int dg_stereo_swap_eyes;
/* Set to 1 by R_RenderPlayerView when left-eye paletted buffer is ready. */
extern int dg_have_stereo_left;
/* 1 when Doom's bottom status bar is visible (viewheight < SCREENHEIGHT). */
extern int dg_sbar_visible;
/* Paletted 320x200 left-eye buffer captured during the first stereo pass. */
extern unsigned char dg_left_video_buf[];
/* Precomputed BT.709 limited-range Y/U/V and BGRA palette LUTs updated in I_SetPalette. */
extern unsigned char dg_pal_y[256];
extern unsigned char dg_pal_u[256];
extern unsigned char dg_pal_v[256];
extern unsigned int dg_pal_bgra[256];

#endif
