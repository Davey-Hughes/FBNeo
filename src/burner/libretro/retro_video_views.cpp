#include "retro_video_views.h"
#include "burn_overlay.h"
#include "retro_artwork.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <stdint.h>
#include <vector>

extern retro_log_printf_t log_cb;

namespace {

static const unsigned kMaxLaySlots = RETRO_VIDEO_SCREENS_MAX - 1;
static const unsigned kRequiredViewFlags =
	RETRO_VIDEO_VIEWS_STATUS_PRESENTS |
	RETRO_VIDEO_VIEWS_STATUS_SCREENS |
	RETRO_VIDEO_VIEWS_STATUS_IMAGES;

struct GelSlotState
{
	bool uploaded;
	unsigned serial;
	INT32 width;
	INT32 height;
	struct retro_video_screen_image image;
	std::vector<UINT32> fallback_buf;
};

struct LayUploadState
{
	bool uploaded;
	unsigned serial;
	unsigned last_generation;
	unsigned rejected_generation;
	char name[64];
	struct retro_video_screen_image image;
};

static GelSlotState s_gel;
static LayUploadState s_lay[kMaxLaySlots];
static bool s_map_active = false;
static unsigned s_last_status = 0;
static unsigned s_rejected_mask = 0;
static bool s_logged_slot_clip = false;

static void views_log(enum retro_log_level level, const char *fmt, ...)
{
	if (!log_cb)
		return;
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	log_cb(level, "%s", buf);
}

static bool is_valid_aspect(float aspect)
{
	uint32_t bits = 0;
	memcpy(&bits, &aspect, sizeof(bits));
	if ((bits & 0x7f800000u) == 0x7f800000u)
		return false;
	return aspect >= 0.01f && aspect <= 100.0f;
}

static float sanitize_opacity(float op)
{
	uint32_t bits = 0;
	memcpy(&bits, &op, sizeof(bits));
	if ((bits & 0x7f800000u) == 0x7f800000u)
		return 0.0f;
	if (op <= 0.0f)
		return 0.0f;
	if (op > 1.0f)
		return 1.0f;
	return op;
}

static unsigned query_views_status(retro_environment_t environ_cb)
{
	if (!environ_cb)
		return 0;
	unsigned status = 0;
	if (!environ_cb(RETRO_ENVIRONMENT_GET_VIDEO_VIEWS_STATUS, &status))
		status = 0;
	if (status != s_last_status) {
		s_rejected_mask = 0;
		s_last_status = status;
	}
	return status;
}

static bool blend_supported(unsigned status, unsigned blend)
{
	if (blend > RETRO_VIDEO_SCREEN_BLEND_NONE)
		return false;
	return (status & (RETRO_VIDEO_VIEWS_STATUS_BLEND_ALPHA << blend)) != 0;
}

static const BurnOverlayInfo *get_valid_gel(void)
{
	const BurnOverlayInfo *gel = BurnOverlayGet();
	if (!gel || gel->width <= 0 || gel->height <= 0 || !gel->fill_xrgb8888)
		return NULL;
	return gel;
}

static unsigned compute_exposed_lay_count(unsigned base_idx)
{
	unsigned raw_count = retro_artwork_slot_count();
	unsigned max_slots = (base_idx < RETRO_VIDEO_SCREENS_MAX)
		? (RETRO_VIDEO_SCREENS_MAX - base_idx)
		: 0u;
	if (raw_count > max_slots) {
		if (!s_logged_slot_clip) {
			views_log(RETRO_LOG_WARN,
				"[FBNeo VideoViews] clipping %u .lay slots to %u due to Screen 1 built-in gel\n",
				raw_count, max_slots);
			s_logged_slot_clip = true;
		}
		return max_slots;
	}
	return raw_count;
}

static bool is_lay_slot_rejected(unsigned slot_idx, unsigned scr_idx, unsigned generation)
{
	if ((s_rejected_mask & (1u << scr_idx)) == 0)
		return false;
	if (s_lay[slot_idx].rejected_generation != generation) {
		s_rejected_mask &= ~(1u << scr_idx);
		return false;
	}
	return true;
}

static bool has_usable_lay_overlay(unsigned status, bool is_tate_mode, unsigned base_idx)
{
	if (is_tate_mode)
		return false;
	if ((status & RETRO_VIDEO_VIEWS_STATUS_BLEND_MULTIPLY) == 0)
		return false;
	if (!retro_artwork_is_enabled() || !retro_artwork_active_view_has_overlay())
		return false;

	unsigned n = compute_exposed_lay_count(base_idx);
	for (unsigned i = 0; i < n; i++) {
		const RetroArtworkLayer *l = retro_artwork_get_slot(i);
		if (!l || !l->active || !l->pixels || l->img_w == 0 || l->img_h == 0)
			continue;
		if (l->blend == RETRO_VIDEO_SCREEN_BLEND_MULTIPLY &&
		    l->x < 1.0f && (l->x + l->width) > 0.0f &&
		    l->y < 1.0f && (l->y + l->height) > 0.0f) {
			unsigned scr_idx = base_idx + i;
			if (!is_lay_slot_rejected(i, scr_idx, l->generation))
				return true;
		}
	}
	return false;
}

static bool any_lay_slot_usable(unsigned status, unsigned lay_count, unsigned base_idx)
{
	if (!retro_artwork_is_enabled())
		return false;
	for (unsigned i = 0; i < lay_count; i++) {
		const RetroArtworkLayer *l = retro_artwork_get_slot(i);
		if (!l || !l->active || !l->pixels || l->img_w == 0 || l->img_h == 0)
			continue;
		if (!blend_supported(status, l->blend))
			continue;
		if (is_lay_slot_rejected(i, base_idx + i, l->generation))
			continue;
		return true;
	}
	return false;
}

static void reset_upload_state_keep_serial(void)
{
	s_gel.uploaded = false;
	s_gel.width = 0;
	s_gel.height = 0;
	std::vector<UINT32>().swap(s_gel.fallback_buf);
	for (unsigned i = 0; i < kMaxLaySlots; i++)
		s_lay[i].uploaded = false;
	s_map_active = false;
}

static void clear_frontend_map(retro_environment_t environ_cb)
{
	if (s_map_active && environ_cb) {
		struct retro_video_views empty;
		memset(&empty, 0, sizeof(empty));
		environ_cb(RETRO_ENVIRONMENT_SET_VIDEO_VIEWS, &empty);
	}
	reset_upload_state_keep_serial();
}

static bool request_lent_buffer(retro_environment_t environ_cb, unsigned scr_idx,
	unsigned width, unsigned height, unsigned format,
	struct retro_video_screen_buffer *out_buf)
{
	if (!environ_cb)
		return false;
	memset(out_buf, 0, sizeof(*out_buf));
	out_buf->screen = scr_idx;
	out_buf->width = width;
	out_buf->height = height;
	out_buf->format = format;
	if (!environ_cb(RETRO_ENVIRONMENT_GET_VIDEO_SCREEN_BUFFER, out_buf))
		return false;
	size_t min_pitch = (size_t)width * sizeof(UINT32);
	return out_buf->data != NULL && out_buf->pitch >= min_pitch;
}

static bool prepare_gel_image(retro_environment_t environ_cb, const BurnOverlayInfo *gel,
	unsigned scr_idx)
{
	unsigned w = (unsigned)gel->width;
	unsigned h = (unsigned)gel->height;
	if (s_gel.uploaded && s_gel.width == gel->width && s_gel.height == gel->height) {
		s_gel.image.data = NULL;
		s_gel.image.serial = s_gel.serial;
		return false;
	}

	struct retro_video_screen_buffer buf;
	if (request_lent_buffer(environ_cb, scr_idx, w, h, RETRO_PIXEL_FORMAT_XRGB8888, &buf)) {
		gel->fill_xrgb8888((UINT32 *)buf.data, buf.pitch);
		s_gel.image.data = buf.data;
		s_gel.image.pitch = buf.pitch;
		std::vector<UINT32>().swap(s_gel.fallback_buf);
	} else {
		size_t pitch = (size_t)w * sizeof(UINT32);
		s_gel.fallback_buf.resize((size_t)w * h);
		gel->fill_xrgb8888(&s_gel.fallback_buf[0], pitch);
		s_gel.image.data = &s_gel.fallback_buf[0];
		s_gel.image.pitch = pitch;
	}

	s_gel.image.width = w;
	s_gel.image.height = h;
	s_gel.image.format = RETRO_PIXEL_FORMAT_XRGB8888;
	s_gel.image.aspect_ratio = 0.0f;
	s_gel.serial++;
	if (s_gel.serial == 0)
		s_gel.serial = 1;
	s_gel.image.serial = s_gel.serial;
	return true;
}

static bool prepare_lay_image(retro_environment_t environ_cb, unsigned slot_idx,
	unsigned scr_idx, const RetroArtworkLayer *l)
{
	LayUploadState &st = s_lay[slot_idx];
	if (st.uploaded && st.last_generation == l->generation) {
		st.image.data = NULL;
		st.image.serial = st.serial;
		return false;
	}

	size_t row_bytes = (size_t)l->img_w * sizeof(UINT32);
	struct retro_video_screen_buffer buf;
	if (request_lent_buffer(environ_cb, scr_idx, l->img_w, l->img_h, l->format, &buf)) {
		if (buf.pitch == row_bytes) {
			memcpy(buf.data, l->pixels, row_bytes * l->img_h);
		} else {
			uint8_t *dst_bytes = (uint8_t *)buf.data;
			for (unsigned row = 0; row < l->img_h; row++) {
				memcpy(dst_bytes + (size_t)row * buf.pitch,
					l->pixels + (size_t)row * l->img_w,
					row_bytes);
			}
		}
		st.image.data = buf.data;
		st.image.pitch = buf.pitch;
	} else {
		st.image.data = l->pixels;
		st.image.pitch = row_bytes;
	}

	st.image.width = l->img_w;
	st.image.height = l->img_h;
	st.image.format = l->format;
	st.image.aspect_ratio = 0.0f;
	st.serial++;
	if (st.serial == 0)
		st.serial = 1;
	st.image.serial = st.serial;
	return true;
}

} // namespace

void retro_video_views_reset(retro_environment_t environ_cb)
{
	clear_frontend_map(environ_cb);

	memset(&s_gel.image, 0, sizeof(s_gel.image));
	s_gel.uploaded = false;
	s_gel.width = 0;
	s_gel.height = 0;
	std::vector<UINT32>().swap(s_gel.fallback_buf);

	for (unsigned i = 0; i < kMaxLaySlots; i++) {
		unsigned saved_serial = s_lay[i].serial;
		memset(&s_lay[i], 0, sizeof(s_lay[i]));
		s_lay[i].serial = saved_serial;
	}
	s_map_active = false;
	s_last_status = 0;
	s_rejected_mask = 0;
	s_logged_slot_clip = false;
	bBurnExternalOverlay = 0;
}

void retro_video_views_prepare_frame(retro_environment_t environ_cb, bool is_tate_mode)
{
	const BurnOverlayInfo *gel = get_valid_gel();
	if (!gel) {
		bBurnExternalOverlay = 0;
		return;
	}

	unsigned status = query_views_status(environ_cb);
	bool can_views = (status & kRequiredViewFlags) == kRequiredViewFlags;
	if (!can_views) {
		bBurnExternalOverlay = 0;
		return;
	}

	bool can_multiply = (status & RETRO_VIDEO_VIEWS_STATUS_BLEND_MULTIPLY) != 0;
	bool gel_can_run = can_multiply && ((s_rejected_mask & (1u << 1)) == 0);
	bool lay_overlay = has_usable_lay_overlay(status, is_tate_mode, 2u);

	bBurnExternalOverlay = (gel_can_run || lay_overlay) ? 1 : 0;
}

void retro_video_views_submit(retro_environment_t environ_cb,
	unsigned game_w, unsigned game_h, float pre_rot_aspect, bool is_tate_mode)
{
	if (!environ_cb || game_w == 0 || game_h == 0)
		return;

	unsigned status = query_views_status(environ_cb);
	bool can_views = (status & kRequiredViewFlags) == kRequiredViewFlags;
	if (!can_views) {
		clear_frontend_map(environ_cb);
		return;
	}

	const BurnOverlayInfo *gel = get_valid_gel();
	bool has_builtin_gel = (gel != NULL);
	unsigned base_idx = has_builtin_gel ? 2u : 1u;
	unsigned lay_count = compute_exposed_lay_count(base_idx);

	bool gel_usable = has_builtin_gel &&
		((status & RETRO_VIDEO_VIEWS_STATUS_BLEND_MULTIPLY) != 0) &&
		((s_rejected_mask & (1u << 1)) == 0);
	bool lay_usable = any_lay_slot_usable(status, lay_count, base_idx);

	if (!gel_usable && !lay_usable) {
		clear_frontend_map(environ_cb);
		return;
	}

	struct retro_video_view view;
	memset(&view, 0, sizeof(view));
	view.x = 0;
	view.y = 0;
	view.width = game_w;
	view.height = game_h;
	view.screen = 0;
	view.eye = RETRO_VIDEO_VIEW_EYE_NONE;
	view.aspect_ratio = is_valid_aspect(pre_rot_aspect) ? pre_rot_aspect : 0.0f;

	struct retro_video_screen screens[RETRO_VIDEO_SCREENS_MAX];
	memset(screens, 0, sizeof(screens));

	// Screen 0: Main
	screens[0].name = "Main";
	screens[0].show = RETRO_VIDEO_SCREEN_SHOW_SHOWN;
	screens[0].state = RETRO_VIDEO_SCREEN_STATE_ACTIVE;

	bool tried_active[RETRO_VIDEO_SCREENS_MAX];
	bool pending_upload[RETRO_VIDEO_SCREENS_MAX];
	unsigned pending_gen[RETRO_VIDEO_SCREENS_MAX];
	memset(tried_active, 0, sizeof(tried_active));
	memset(pending_upload, 0, sizeof(pending_upload));
	memset(pending_gen, 0, sizeof(pending_gen));

	// Screen 1: Built-in Color Overlay (if this game has a gel driver)
	if (has_builtin_gel) {
		bool gel_enabled = (!gel->is_enabled || gel->is_enabled() != 0);
		bool lay_overlay = has_usable_lay_overlay(status, is_tate_mode, base_idx);
		bool gel_active = gel_usable && gel_enabled && !lay_overlay;

		screens[1].name = "Color Overlay";
		screens[1].flags = 0;
		screens[1].show = RETRO_VIDEO_SCREEN_SHOW_LAYER;
		screens[1].base = 0;
		screens[1].blend = RETRO_VIDEO_SCREEN_BLEND_MULTIPLY;
		screens[1].z = 10;

		if (gel_active) {
			tried_active[1] = true;
			screens[1].state = RETRO_VIDEO_SCREEN_STATE_ACTIVE;
			screens[1].x = 0.0f;
			screens[1].y = 0.0f;
			screens[1].width = 1.0f;
			screens[1].height = 1.0f;
			pending_upload[1] = prepare_gel_image(environ_cb, gel, 1u);
			screens[1].image = &s_gel.image;
		} else {
			screens[1].state = RETRO_VIDEO_SCREEN_STATE_ABSENT;
			if (gel_usable && s_gel.uploaded &&
			    s_gel.width == gel->width && s_gel.height == gel->height) {
				s_gel.image.data = NULL;
				s_gel.image.serial = s_gel.serial;
				screens[1].image = &s_gel.image;
			} else {
				screens[1].image = NULL;
				s_gel.uploaded = false;
			}
		}
	}

	// Screens base_idx .. base_idx + lay_count - 1: .lay slots
	bool art_enabled = retro_artwork_is_enabled();
	for (unsigned i = 0; i < lay_count; i++) {
		unsigned scr_idx = base_idx + i;
		const RetroArtworkLayer *l = retro_artwork_get_slot(i);
		LayUploadState &st = s_lay[i];

		if (l && l->active && l->name[0])
			snprintf(st.name, sizeof(st.name), "%s", l->name);

		screens[scr_idx].name = st.name[0] ? st.name : NULL;
		screens[scr_idx].flags = RETRO_VIDEO_SCREEN_FLAG_UPRIGHT;
		screens[scr_idx].show = RETRO_VIDEO_SCREEN_SHOW_LAYER;
		screens[scr_idx].base = 0;
		screens[scr_idx].blend = l ? l->blend : RETRO_VIDEO_SCREEN_BLEND_ALPHA;
		screens[scr_idx].z = l ? l->z : 0;
		screens[scr_idx].opacity = l ? sanitize_opacity(l->opacity) : 0.0f;

		bool slot_has_pixels = art_enabled && l && l->active && l->pixels != NULL &&
			l->img_w > 0 && l->img_h > 0;
		bool slot_usable = slot_has_pixels &&
			blend_supported(status, l->blend) &&
			!is_lay_slot_rejected(i, scr_idx, l->generation);

		if (slot_usable && !is_tate_mode) {
			tried_active[scr_idx] = true;
			screens[scr_idx].state = RETRO_VIDEO_SCREEN_STATE_ACTIVE;
			screens[scr_idx].x = l->x;
			screens[scr_idx].y = l->y;
			screens[scr_idx].width = l->width;
			screens[scr_idx].height = l->height;
			pending_upload[scr_idx] = prepare_lay_image(environ_cb, i, scr_idx, l);
			pending_gen[scr_idx] = l->generation;
			screens[scr_idx].image = &st.image;
		} else {
			screens[scr_idx].state = RETRO_VIDEO_SCREEN_STATE_ABSENT;
			if (slot_usable && is_tate_mode && st.uploaded && st.last_generation == l->generation) {
				st.image.data = NULL;
				st.image.serial = st.serial;
				screens[scr_idx].image = &st.image;
			} else {
				screens[scr_idx].image = NULL;
				st.uploaded = false;
			}
		}
	}

	unsigned left_out = 0;
	struct retro_video_views views;
	memset(&views, 0, sizeof(views));
	views.views = &view;
	views.num_views = 1;
	views.flags = RETRO_VIDEO_VIEWS_FLAG_SCREENS;
	views.num_screens = base_idx + lay_count;
	views.screens = screens;
	views.screens_left_out = &left_out;

	bool ok = environ_cb(RETRO_ENVIRONMENT_SET_VIDEO_VIEWS, &views);

	// Release lent/fallback pixel pointers and temporary fallback buffer unconditionally.
	s_gel.image.data = NULL;
	std::vector<UINT32>().swap(s_gel.fallback_buf);
	for (unsigned i = 0; i < kMaxLaySlots; i++)
		s_lay[i].image.data = NULL;

	if (!ok)
		return;

	s_map_active = true;

	if (has_builtin_gel) {
		if (tried_active[1]) {
			if (left_out & (1u << 1)) {
				s_gel.uploaded = false;
				s_rejected_mask |= (1u << 1);
			} else if (pending_upload[1]) {
				s_gel.uploaded = true;
				s_gel.width = gel->width;
				s_gel.height = gel->height;
			}
		} else if (left_out & (1u << 1)) {
			s_gel.uploaded = false;
		}
	}

	for (unsigned i = 0; i < lay_count; i++) {
		unsigned scr_idx = base_idx + i;
		if (tried_active[scr_idx]) {
			if (left_out & (1u << scr_idx)) {
				s_lay[i].uploaded = false;
				s_lay[i].rejected_generation = pending_gen[scr_idx];
				s_rejected_mask |= (1u << scr_idx);
			} else if (pending_upload[scr_idx]) {
				s_lay[i].uploaded = true;
				s_lay[i].last_generation = pending_gen[scr_idx];
			}
		} else if (left_out & (1u << scr_idx)) {
			s_lay[i].uploaded = false;
		}
	}
}
