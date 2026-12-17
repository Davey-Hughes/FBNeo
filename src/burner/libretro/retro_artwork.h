#ifndef RETRO_ARTWORK_H
#define RETRO_ARTWORK_H

#pragma once

#include <libretro.h>
#include <vector>

#if !defined(_BURNH_H) && !defined(DRIVER_H) && !defined(OSD_CPU_H) && !defined(__7Z_TYPES_H) && !defined(__LIBCHDR_CORETYPES_H__) && !defined(_BASETSD_H_) && !defined(_BASETSD_H)
typedef unsigned int UINT32;
#endif

struct RetroArtworkLayer
{
	bool active;
	unsigned slot;
	char name[64];
	unsigned blend;
	unsigned z;
	float x, y, width, height;
	float opacity;
	unsigned img_w, img_h;
	unsigned format;
	const UINT32 *pixels;
	unsigned generation;
};

void retro_artwork_reset(void);
void retro_artwork_discover(const char *system_dir, const char *rom_name, const char *parent_name, unsigned max_slots);
void retro_artwork_push_options(std::vector<const retro_core_option_v2_definition*> &vars_systems);
void retro_artwork_apply_variables(retro_environment_t env_cb);
bool retro_artwork_is_enabled(void);
unsigned retro_artwork_slot_count(void);
const RetroArtworkLayer *retro_artwork_get_slot(unsigned slot);
bool retro_artwork_active_view_has_overlay(void);

#endif
