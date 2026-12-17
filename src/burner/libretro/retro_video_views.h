#ifndef RETRO_VIDEO_VIEWS_H
#define RETRO_VIDEO_VIEWS_H

#pragma once

#include <libretro.h>

void retro_video_views_reset(retro_environment_t environ_cb);
void retro_video_views_prepare_frame(retro_environment_t environ_cb, bool is_tate_mode);
void retro_video_views_submit(retro_environment_t environ_cb, unsigned game_w, unsigned game_h, float pre_rot_aspect, bool is_tate_mode);

#endif
