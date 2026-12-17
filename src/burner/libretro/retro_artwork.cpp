#include "retro_artwork.h"

#include <formats/rxml.h>
#include <retro_dirent.h>
#include <file/file_path.h>
#include <streams/file_stream.h>

#include "spng.h"
#include "unzip.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdint.h>
#include <string>
#include <vector>

extern retro_log_printf_t log_cb;

namespace {

static const unsigned kMaxImageDim         = 4096;
static const unsigned kMaxViewOptions      = 32;
static const size_t   kMaxPackFileBytes    = 64u * 1024u * 1024u;
static const float    kBoundsLimit         = 64.0f;
static const int      kMaxGroupDepth       = 16;

enum LayOrientFlags
{
	ORIENT_NONE    = 0,
	ORIENT_FLIP_X  = 1 << 0,
	ORIENT_FLIP_Y  = 1 << 1,
	ORIENT_SWAP_XY = 1 << 2
};

enum LayCompKind
{
	COMP_RECT = 0,
	COMP_IMAGE
};

enum LayItemTag
{
	TAG_BACKDROP = 0,
	TAG_OVERLAY,
	TAG_BEZEL,
	TAG_CPANEL,
	TAG_MARQUEE,
	TAG_ELEMENT
};

struct LayRect
{
	float x;
	float y;
	float width;
	float height;
};

struct LayColor
{
	float r;
	float g;
	float b;
	float a;
};

struct LayComponent
{
	LayCompKind kind;
	bool has_bounds;
	LayRect bounds;
	LayColor color;
	unsigned orient;
	std::string file;
	std::string alphafile;
};

struct LayElement
{
	std::string name;
	unsigned orient;
	bool has_color;
	LayColor color;
	std::vector<LayComponent> components;
};

struct LayGroup
{
	std::string name;
	bool has_explicit_bounds;
	bool has_bounds;
	LayRect bounds;
	const struct rxml_node *node;
};

struct LayViewItem
{
	std::string element_ref;
	std::string layer_name;
	unsigned blend;
	unsigned z;
	float x;
	float y;
	float width;
	float height;
	LayColor color;
	unsigned orient;
	bool has_cutout;
	int global_slot;
};

struct LayView
{
	std::string name;
	std::vector<LayViewItem> items;
};

struct LaySlotState
{
	RetroArtworkLayer layer;
	std::vector<UINT32> pixel_buf;
	std::string pixel_sig;
};

struct RxmlDocGuard
{
	rxml_document_t *doc;
	explicit RxmlDocGuard(rxml_document_t *d) : doc(d) {}
	~RxmlDocGuard() { if (doc) rxml_free_document(doc); }
private:
	RxmlDocGuard(const RxmlDocGuard &);
	RxmlDocGuard &operator=(const RxmlDocGuard &);
};

struct SpngCtxGuard
{
	spng_ctx *ctx;
	explicit SpngCtxGuard(spng_ctx *c) : ctx(c) {}
	~SpngCtxGuard() { if (ctx) spng_ctx_free(ctx); }
private:
	SpngCtxGuard(const SpngCtxGuard &);
	SpngCtxGuard &operator=(const SpngCtxGuard &);
};

struct UnzFileGuard
{
	unzFile uf;
	explicit UnzFileGuard(unzFile u) : uf(u) {}
	~UnzFileGuard() { if (uf) unzClose(uf); }
private:
	UnzFileGuard(const UnzFileGuard &);
	UnzFileGuard &operator=(const UnzFileGuard &);
};

struct UnzCurFileGuard
{
	unzFile uf;
	bool open;
	explicit UnzCurFileGuard(unzFile u) : uf(u), open(false) {}
	~UnzCurFileGuard() { close(); }
	int close()
	{
		if (!open || !uf)
			return UNZ_OK;
		open = false;
		return unzCloseCurrentFile(uf);
	}
private:
	UnzCurFileGuard(const UnzCurFileGuard &);
	UnzCurFileGuard &operator=(const UnzCurFileGuard &);
};

struct RdirGuard
{
	struct RDIR *dir;
	explicit RdirGuard(struct RDIR *d) : dir(d) {}
	~RdirGuard() { if (dir) retro_closedir(dir); }
private:
	RdirGuard(const RdirGuard &);
	RdirGuard &operator=(const RdirGuard &);
};

struct RfileGuard
{
	RFILE *fp;
	explicit RfileGuard(RFILE *f) : fp(f) {}
	~RfileGuard() { if (fp) filestream_close(fp); }
private:
	RfileGuard(const RfileGuard &);
	RfileGuard &operator=(const RfileGuard &);
};

static std::string s_pack_path;
static std::string s_lay_subdir;
static bool s_pack_is_zip = false;

static std::vector<LayElement> s_elements;
static std::vector<LayView> s_views;
static std::vector<LaySlotState> s_slots;

static bool s_enabled = true;
static bool s_view_activated = false;
static int s_active_view_idx = -1;
static int s_auto_view_idx = 0;

static std::vector<std::string> s_view_opt_values;
static retro_core_option_v2_definition s_view_opt_def;

static struct retro_core_option_v2_definition s_artwork_opt_def = {
	"fbneo-artwork",
	"Cabinet Artwork (Video Views)",
	NULL,
	"Display external MAME .lay cabinet artwork layers (bezels, backdrops, color overlays) via Video Views",
	NULL,
	"video",
	{
		{ "enabled",  NULL },
		{ "disabled", NULL },
		{ NULL,       NULL }
	},
	"enabled"
};

static void artwork_log(enum retro_log_level level, const char *fmt, ...)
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

static char ascii_tolower(char c)
{
	unsigned char uc = (unsigned char)c;
	if (uc >= 'A' && uc <= 'Z')
		return (char)(uc + ('a' - 'A'));
	return c;
}

static bool str_ieq(const char *a, const char *b)
{
	if (!a || !b)
		return false;
	while (*a && *b) {
		if (ascii_tolower(*a) != ascii_tolower(*b))
			return false;
		a++;
		b++;
	}
	return *a == '\0' && *b == '\0';
}

static bool str_ends_with_ci(const std::string &s, const char *suffix)
{
	size_t slen = strlen(suffix);
	if (s.size() < slen)
		return false;
	size_t off = s.size() - slen;
	for (size_t i = 0; i < slen; i++) {
		if (ascii_tolower(s[off + i]) != ascii_tolower(suffix[i]))
			return false;
	}
	return true;
}

static bool str_contains_ci(const std::string &haystack, const char *needle)
{
	size_t nlen = strlen(needle);
	if (nlen == 0)
		return true;
	if (haystack.size() < nlen)
		return false;
	for (size_t i = 0; i <= haystack.size() - nlen; i++) {
		bool match = true;
		for (size_t j = 0; j < nlen; j++) {
			if (ascii_tolower(haystack[i + j]) != ascii_tolower(needle[j])) {
				match = false;
				break;
			}
		}
		if (match)
			return true;
	}
	return false;
}

static std::string trim_ascii(const char *s)
{
	if (!s)
		return std::string();
	while (*s && std::isspace((unsigned char)*s))
		s++;
	const char *end = s + strlen(s);
	while (end > s && std::isspace((unsigned char)end[-1]))
		end--;
	return std::string(s, (size_t)(end - s));
}

static bool is_finite_float(float v)
{
	uint32_t bits = 0;
	memcpy(&bits, &v, sizeof(bits));
	return (bits & 0x7f800000u) != 0x7f800000u;
}

static bool is_finite_double(double v)
{
	uint64_t bits = 0;
	memcpy(&bits, &v, sizeof(bits));
	const uint64_t exp_mask = (uint64_t)0x7ff00000u << 32;
	return (bits & exp_mask) != exp_mask;
}

static bool parse_float(const char *s, float *out)
{
	std::string t = trim_ascii(s);
	if (t.empty())
		return false;
	errno = 0;
	char *endp = NULL;
	double d = strtod(t.c_str(), &endp);
	if (errno == ERANGE || !endp || *endp != '\0' || !is_finite_double(d))
		return false;
	float f = (float)d;
	if (!is_finite_float(f))
		return false;
	*out = f;
	return true;
}

static bool parse_int(const char *s, int *out)
{
	std::string t = trim_ascii(s);
	if (t.empty())
		return false;
	errno = 0;
	char *endp = NULL;
	long v = strtol(t.c_str(), &endp, 10);
	if (errno == ERANGE || !endp || *endp != '\0')
		return false;
	if (v < -2147483647L - 1L || v > 2147483647L)
		return false;
	*out = (int)v;
	return true;
}

static float clamp01(float v)
{
	if (v < 0.0f) return 0.0f;
	if (v > 1.0f) return 1.0f;
	return v;
}

static int round_to_int(float v)
{
	return (v >= 0.0f) ? (int)(v + 0.5f) : (int)(v - 0.5f);
}

static int round_clamped_int(float v, int lo, int hi)
{
	uint32_t bits = 0;
	memcpy(&bits, &v, sizeof(bits));
	if ((bits & 0x7f800000u) == 0x7f800000u) {
		if ((bits & 0x007fffffu) != 0)
			return lo;
		return (bits & 0x80000000u) ? lo : hi;
	}
	if (v <= (float)lo)
		return lo;
	if (v >= (float)hi)
		return hi;
	return round_to_int(v);
}

static unsigned char clamp_u8_round(float v)
{
	if (v <= 0.0f) return 0;
	if (v >= 255.0f) return 255;
	return (unsigned char)(v + 0.5f);
}

static bool node_is(const struct rxml_node *n, const char *tag)
{
	return n && n->name && str_ieq(n->name, tag);
}

static const char *node_attrib_ci(const struct rxml_node *n, const char *attr)
{
	if (!n || !attr)
		return NULL;
	for (const struct rxml_attrib_node *a = n->attrib; a; a = a->next) {
		if (a->attrib && str_ieq(a->attrib, attr))
			return a->value;
	}
	return NULL;
}

static bool parse_bool_no(const char *v)
{
	if (!v) return false;
	std::string t = trim_ascii(v);
	return str_ieq(t.c_str(), "no") || str_ieq(t.c_str(), "0") || str_ieq(t.c_str(), "false");
}

static bool parse_bool_yes(const char *v)
{
	if (!v) return false;
	std::string t = trim_ascii(v);
	return str_ieq(t.c_str(), "yes") || str_ieq(t.c_str(), "1") || str_ieq(t.c_str(), "true");
}

static unsigned orientation_add(unsigned a, unsigned b)
{
	if (b & ORIENT_SWAP_XY) {
		a = ((a & ORIENT_FLIP_X) ? (unsigned)ORIENT_FLIP_Y : 0u) |
		    ((a & ORIENT_FLIP_Y) ? (unsigned)ORIENT_FLIP_X : 0u) |
		    (a & ORIENT_SWAP_XY);
	}
	return a ^ b;
}

static unsigned parse_orientation_node(const struct rxml_node *node)
{
	unsigned orient = ORIENT_NONE;
	const char *rot = node_attrib_ci(node, "rotate");
	if (rot) {
		int deg = 0;
		if (parse_int(rot, &deg)) {
			deg = ((deg % 360) + 360) % 360;
			if (deg == 90)
				orient = ORIENT_SWAP_XY | ORIENT_FLIP_X;
			else if (deg == 180)
				orient = ORIENT_FLIP_X | ORIENT_FLIP_Y;
			else if (deg == 270)
				orient = ORIENT_SWAP_XY | ORIENT_FLIP_Y;
		}
	}
	if (parse_bool_yes(node_attrib_ci(node, "swapxy")))
		orient ^= ORIENT_SWAP_XY;
	if (parse_bool_yes(node_attrib_ci(node, "flipx")))
		orient ^= ORIENT_FLIP_X;
	if (parse_bool_yes(node_attrib_ci(node, "flipy")))
		orient ^= ORIENT_FLIP_Y;
	return orient;
}

static void apply_orientation_rgba(
	const std::vector<uint8_t> &src, unsigned sw, unsigned sh, unsigned orient,
	std::vector<uint8_t> *dst, unsigned *dw, unsigned *dh)
{
	if (orient == ORIENT_NONE) {
		*dst = src;
		*dw = sw;
		*dh = sh;
		return;
	}
	bool swap = (orient & ORIENT_SWAP_XY) != 0;
	bool fx   = (orient & ORIENT_FLIP_X) != 0;
	bool fy   = (orient & ORIENT_FLIP_Y) != 0;
	unsigned out_w = swap ? sh : sw;
	unsigned out_h = swap ? sw : sh;
	dst->resize((size_t)out_w * out_h * 4);
	for (unsigned dy = 0; dy < out_h; dy++) {
		unsigned ry = fy ? (out_h - 1u - dy) : dy;
		for (unsigned dx = 0; dx < out_w; dx++) {
			unsigned rx = fx ? (out_w - 1u - dx) : dx;
			unsigned sx = swap ? ry : rx;
			unsigned sy = swap ? rx : ry;
			size_t si = ((size_t)sy * sw + sx) * 4;
			size_t di = ((size_t)dy * out_w + dx) * 4;
			(*dst)[di + 0] = src[si + 0];
			(*dst)[di + 1] = src[si + 1];
			(*dst)[di + 2] = src[si + 2];
			(*dst)[di + 3] = src[si + 3];
		}
	}
	*dw = out_w;
	*dh = out_h;
}

static bool parse_bounds_axis(const char *apos, const char *astart,
	const char *acenter, const char *asize, const char *aend,
	float *out_pos, float *out_size)
{
	float pos = 0.0f;
	float size = 0.0f;

	if (apos) {
		if (!parse_float(apos, &pos))
			return false;
	} else if (astart) {
		if (!parse_float(astart, &pos))
			return false;
	} else if (acenter) {
		float center = 0.0f;
		if (!asize || !parse_float(acenter, &center) || !parse_float(asize, &size))
			return false;
		pos = center - size * 0.5f;
		if (!is_finite_float(pos) || !is_finite_float(size) || size <= 0.0f)
			return false;
		*out_pos = pos;
		*out_size = size;
		return true;
	}

	if (asize) {
		if (!parse_float(asize, &size))
			return false;
	} else if (aend) {
		float end = 0.0f;
		if (!parse_float(aend, &end))
			return false;
		size = end - pos;
	}

	if (!is_finite_float(pos) || !is_finite_float(size) || size <= 0.0f)
		return false;

	*out_pos = pos;
	*out_size = size;
	return true;
}

static bool parse_bounds_node(const struct rxml_node *node, LayRect *out)
{
	const char *ax  = node_attrib_ci(node, "x");
	const char *ay  = node_attrib_ci(node, "y");
	const char *aw  = node_attrib_ci(node, "width");
	const char *ah  = node_attrib_ci(node, "height");
	const char *al  = node_attrib_ci(node, "left");
	const char *at  = node_attrib_ci(node, "top");
	const char *ar  = node_attrib_ci(node, "right");
	const char *ab  = node_attrib_ci(node, "bottom");
	const char *axc = node_attrib_ci(node, "xc");
	const char *ayc = node_attrib_ci(node, "yc");

	if (!ax && !ay && !aw && !ah && !al && !at && !ar && !ab && !axc && !ayc)
		return false;

	float x = 0.0f;
	float y = 0.0f;
	float w = 0.0f;
	float h = 0.0f;

	if (!parse_bounds_axis(ax, al, axc, aw, ar, &x, &w))
		return false;
	if (!parse_bounds_axis(ay, at, ayc, ah, ab, &y, &h))
		return false;

	out->x = x;
	out->y = y;
	out->width = w;
	out->height = h;
	return true;
}

static LayColor default_color(void)
{
	LayColor c = { 1.0f, 1.0f, 1.0f, 1.0f };
	return c;
}

static bool parse_color_node(const struct rxml_node *node, LayColor *out)
{
	LayColor c = default_color();
	const char *sr = node_attrib_ci(node, "red");
	const char *sg = node_attrib_ci(node, "green");
	const char *sb = node_attrib_ci(node, "blue");
	const char *sa = node_attrib_ci(node, "alpha");

	if (sr) {
		if (!parse_float(sr, &c.r)) return false;
		c.r = clamp01(c.r);
	}
	if (sg) {
		if (!parse_float(sg, &c.g)) return false;
		c.g = clamp01(c.g);
	}
	if (sb) {
		if (!parse_float(sb, &c.b)) return false;
		c.b = clamp01(c.b);
	}
	if (sa) {
		if (!parse_float(sa, &c.a)) return false;
		c.a = clamp01(c.a);
	}
	*out = c;
	return true;
}

static LayColor combine_colors(const LayColor &a, const LayColor &b)
{
	LayColor c;
	c.r = a.r * b.r;
	c.g = a.g * b.g;
	c.b = a.b * b.b;
	c.a = a.a * b.a;
	return c;
}

static std::string strip_trailing_slashes(const char *s)
{
	if (!s)
		return std::string();
	std::string out(s);
	while (!out.empty() && (out[out.size() - 1] == '/' || out[out.size() - 1] == '\\'))
		out.erase(out.size() - 1);
	return out;
}

static bool normalize_rel_path(const std::string &in, std::string *out)
{
	std::string s = in;
	for (size_t i = 0; i < s.size(); i++) {
		if (s[i] == '\\')
			s[i] = '/';
	}
	if (s.find(':') != std::string::npos)
		return false;

	std::string normalized;
	size_t start = 0;
	while (start < s.size()) {
		size_t slash = s.find('/', start);
		size_t len = (slash == std::string::npos) ? (s.size() - start) : (slash - start);
		std::string seg = s.substr(start, len);
		if (seg == "..")
			return false;
		if (!seg.empty() && seg != ".") {
			if (!normalized.empty())
				normalized += '/';
			normalized += seg;
		}
		if (slash == std::string::npos)
			break;
		start = slash + 1;
	}
	if (normalized.empty())
		return false;
	*out = normalized;
	return true;
}

static std::string parent_subdir_of(const std::string &entry_path)
{
	std::string norm;
	if (!normalize_rel_path(entry_path, &norm))
		return std::string();
	size_t slash = norm.find_last_of('/');
	if (slash == std::string::npos)
		return std::string();
	return norm.substr(0, slash + 1);
}

static bool read_disk_file_bytes(const std::string &full_path, std::vector<uint8_t> *out)
{
	RfileGuard fg(filestream_open(full_path.c_str(),
		RETRO_VFS_FILE_ACCESS_READ, RETRO_VFS_FILE_ACCESS_HINT_NONE));
	if (!fg.fp)
		return false;
	int64_t sz = filestream_get_size(fg.fp);
	if (sz < 0 || (uint64_t)sz > (uint64_t)kMaxPackFileBytes)
		return false;
	out->resize((size_t)sz);
	if (sz > 0) {
		int64_t got = filestream_read(fg.fp, &(*out)[0], sz);
		if (got != sz) {
			out->clear();
			return false;
		}
	}
	return true;
}

static bool resolve_dir_entry_ci(const std::string &base_dir, const std::string &rel, std::string *resolved)
{
	std::string cur = base_dir;
	size_t start = 0;
	while (start < rel.size()) {
		size_t slash = rel.find('/', start);
		size_t len = (slash == std::string::npos) ? (rel.size() - start) : (slash - start);
		std::string seg = rel.substr(start, len);
		if (!seg.empty() && seg != ".") {
			bool want_dir = (slash != std::string::npos);
			std::string matched;
			RdirGuard dg(retro_opendir_include_hidden(cur.c_str(), false));
			if (!dg.dir || retro_dirent_error(dg.dir))
				return false;
			while (retro_readdir(dg.dir)) {
				const char *name = retro_dirent_get_name(dg.dir);
				if (!name)
					continue;
				if (str_ieq(name, seg.c_str())) {
					bool is_d = retro_dirent_is_dir(dg.dir, NULL);
					if (want_dir == is_d) {
						matched = name;
						break;
					}
				}
			}
			if (matched.empty())
				return false;
			cur += PATH_DEFAULT_SLASH_C();
			cur += matched;
		}
		if (slash == std::string::npos)
			break;
		start = slash + 1;
	}
	*resolved = cur;
	return true;
}

static bool read_pack_dir_file(const std::string &base_dir, const std::string &lay_subdir,
	const std::string &rel, std::vector<uint8_t> *out)
{
	std::string norm;
	if (!normalize_rel_path(rel, &norm))
		return false;

	std::vector<std::string> candidates;
	if (!lay_subdir.empty())
		candidates.push_back(lay_subdir + norm);
	candidates.push_back(norm);

	for (size_t i = 0; i < candidates.size(); i++) {
		std::string exact = base_dir + PATH_DEFAULT_SLASH_C() + candidates[i];
		if (read_disk_file_bytes(exact, out))
			return true;
		std::string ci_path;
		if (resolve_dir_entry_ci(base_dir, candidates[i], &ci_path) &&
		    read_disk_file_bytes(ci_path, out))
			return true;
	}
	return false;
}

static bool locate_zip_entry_ci(unzFile uf, const std::string &target_norm)
{
	if (target_norm.size() < 256 && unzLocateFile(uf, target_norm.c_str(), 2) == UNZ_OK)
		return true;

	if (unzGoToFirstFile(uf) != UNZ_OK)
		return false;
	for (;;) {
		char entry_name[512];
		if (unzGetCurrentFileInfo64(uf, NULL, entry_name, sizeof(entry_name) - 1,
		                            NULL, 0, NULL, 0) == UNZ_OK) {
			entry_name[sizeof(entry_name) - 1] = '\0';
			std::string norm_entry;
			if (normalize_rel_path(entry_name, &norm_entry) &&
			    str_ieq(norm_entry.c_str(), target_norm.c_str()))
				return true;
		}
		if (unzGoToNextFile(uf) != UNZ_OK)
			break;
	}
	return false;
}

static bool read_current_zip_entry(unzFile uf, std::vector<uint8_t> *out)
{
	unz_file_info64 info;
	memset(&info, 0, sizeof(info));
	if (unzGetCurrentFileInfo64(uf, &info, NULL, 0, NULL, 0, NULL, 0) != UNZ_OK)
		return false;
	if (info.uncompressed_size > kMaxPackFileBytes)
		return false;

	UnzCurFileGuard cfg(uf);
	if (unzOpenCurrentFile(uf) != UNZ_OK)
		return false;
	cfg.open = true;

	out->clear();
	if (info.uncompressed_size > 0)
		out->reserve((size_t)info.uncompressed_size);

	uint8_t chunk[16384];
	for (;;) {
		int n = unzReadCurrentFile(uf, chunk, sizeof(chunk));
		if (n < 0)
			return false;
		if (n == 0)
			break;
		if (out->size() + (size_t)n > kMaxPackFileBytes)
			return false;
		out->insert(out->end(), chunk, chunk + n);
	}
	return cfg.close() == UNZ_OK;
}

static bool read_pack_zip_file(unzFile uf, const std::string &lay_subdir,
	const std::string &rel, std::vector<uint8_t> *out)
{
	std::string norm;
	if (!normalize_rel_path(rel, &norm))
		return false;

	if (!lay_subdir.empty()) {
		std::string sub_target = lay_subdir + norm;
		if (locate_zip_entry_ci(uf, sub_target) && read_current_zip_entry(uf, out))
			return true;
	}
	if (locate_zip_entry_ci(uf, norm) && read_current_zip_entry(uf, out))
		return true;
	return false;
}

static bool read_active_pack_file(unzFile cached_uf, const std::string &rel, std::vector<uint8_t> *out)
{
	if (s_pack_path.empty())
		return false;
	if (s_pack_is_zip) {
		if (cached_uf)
			return read_pack_zip_file(cached_uf, s_lay_subdir, rel, out);
		UnzFileGuard ufg(unzOpen(s_pack_path.c_str()));
		if (!ufg.uf)
			return false;
		return read_pack_zip_file(ufg.uf, s_lay_subdir, rel, out);
	}
	return read_pack_dir_file(s_pack_path, s_lay_subdir, rel, out);
}

static bool find_lay_in_zip(const std::string &zip_path, const char *rom_name,
	const char *parent_name, std::string *out_xml, std::string *out_subdir)
{
	UnzFileGuard ufg(unzOpen(zip_path.c_str()));
	if (!ufg.uf)
		return false;

	std::vector<std::string> targets;
	targets.push_back("default.lay");
	if (rom_name && rom_name[0])
		targets.push_back(std::string(rom_name) + ".lay");
	if (parent_name && parent_name[0] && (!rom_name || strcmp(parent_name, rom_name) != 0))
		targets.push_back(std::string(parent_name) + ".lay");

	std::vector<uint8_t> raw;
	for (size_t i = 0; i < targets.size(); i++) {
		if (locate_zip_entry_ci(ufg.uf, targets[i]) && read_current_zip_entry(ufg.uf, &raw)) {
			out_xml->assign((const char *)(raw.empty() ? "" : (const char *)&raw[0]), raw.size());
			*out_subdir = parent_subdir_of(targets[i]);
			return true;
		}
	}

	// Fallback: first .lay at root, else first .lay anywhere
	std::string best_root;
	std::string best_any;
	if (unzGoToFirstFile(ufg.uf) == UNZ_OK) {
		for (;;) {
			char entry_name[512];
			if (unzGetCurrentFileInfo64(ufg.uf, NULL, entry_name, sizeof(entry_name) - 1,
			                            NULL, 0, NULL, 0) == UNZ_OK) {
				entry_name[sizeof(entry_name) - 1] = '\0';
				std::string norm;
				if (normalize_rel_path(entry_name, &norm) && str_ends_with_ci(norm, ".lay")) {
					bool at_root = (norm.find('/') == std::string::npos);
					if (at_root && (best_root.empty() || norm < best_root))
						best_root = norm;
					if (best_any.empty() || norm < best_any)
						best_any = norm;
				}
			}
			if (unzGoToNextFile(ufg.uf) != UNZ_OK)
				break;
		}
	}

	const std::string &chosen = !best_root.empty() ? best_root : best_any;
	if (!chosen.empty() && locate_zip_entry_ci(ufg.uf, chosen) && read_current_zip_entry(ufg.uf, &raw)) {
		out_xml->assign((const char *)(raw.empty() ? "" : (const char *)&raw[0]), raw.size());
		*out_subdir = parent_subdir_of(chosen);
		return true;
	}
	return false;
}

static bool find_lay_in_dir(const std::string &dir_path, const char *rom_name,
	const char *parent_name, std::string *out_xml)
{
	if (!path_is_directory(dir_path.c_str()))
		return false;

	RdirGuard dg(retro_opendir_include_hidden(dir_path.c_str(), false));
	if (!dg.dir || retro_dirent_error(dg.dir))
		return false;

	std::vector<std::string> lay_files;
	while (retro_readdir(dg.dir)) {
		const char *name = retro_dirent_get_name(dg.dir);
		if (!name || retro_dirent_is_dir(dg.dir, NULL))
			continue;
		std::string s(name);
		if (str_ends_with_ci(s, ".lay"))
			lay_files.push_back(s);
	}
	if (lay_files.empty())
		return false;

	std::sort(lay_files.begin(), lay_files.end());

	std::vector<std::string> preferred;
	preferred.push_back("default.lay");
	if (rom_name && rom_name[0])
		preferred.push_back(std::string(rom_name) + ".lay");
	if (parent_name && parent_name[0] && (!rom_name || strcmp(parent_name, rom_name) != 0))
		preferred.push_back(std::string(parent_name) + ".lay");

	std::string chosen;
	for (size_t p = 0; p < preferred.size() && chosen.empty(); p++) {
		for (size_t i = 0; i < lay_files.size(); i++) {
			if (str_ieq(lay_files[i].c_str(), preferred[p].c_str())) {
				chosen = lay_files[i];
				break;
			}
		}
	}
	if (chosen.empty())
		chosen = lay_files[0];

	std::vector<uint8_t> raw;
	std::string full = dir_path + PATH_DEFAULT_SLASH_C() + chosen;
	if (!read_disk_file_bytes(full, &raw))
		return false;
	out_xml->assign((const char *)(raw.empty() ? "" : (const char *)&raw[0]), raw.size());
	return true;
}

static const LayElement *find_element(const std::string &name)
{
	if (name.empty())
		return NULL;
	for (size_t i = 0; i < s_elements.size(); i++) {
		if (s_elements[i].name == name)
			return &s_elements[i];
	}
	for (size_t i = 0; i < s_elements.size(); i++) {
		if (str_ieq(s_elements[i].name.c_str(), name.c_str()))
			return &s_elements[i];
	}
	return NULL;
}

static int find_group_index(const std::vector<LayGroup> &groups, const std::string &name)
{
	if (name.empty())
		return -1;
	for (size_t i = 0; i < groups.size(); i++) {
		if (groups[i].name == name)
			return (int)i;
	}
	for (size_t i = 0; i < groups.size(); i++) {
		if (str_ieq(groups[i].name.c_str(), name.c_str()))
			return (int)i;
	}
	return -1;
}

static const LayGroup *find_group(const std::vector<LayGroup> &groups, const std::string &name)
{
	int idx = find_group_index(groups, name);
	return (idx >= 0) ? &groups[(size_t)idx] : NULL;
}

static bool component_matches_default_state(const char *state_attr)
{
	if (!state_attr)
		return true;

	const char *p = state_attr;
	while (*p) {
		while (*p && (std::isspace((unsigned char)*p) || *p == ',' || *p == ';'))
			p++;
		if (!*p)
			break;
		const char *start = p;
		while (*p && !std::isspace((unsigned char)*p) && *p != ',' && *p != ';')
			p++;
		std::string tok(start, (size_t)(p - start));
		int st = -1;
		if (parse_int(tok.c_str(), &st) && st == 0)
			return true;
	}
	return false;
}

static void parse_element_node(const struct rxml_node *el_node)
{
	const char *name = node_attrib_ci(el_node, "name");
	if (!name || !name[0])
		return;

	LayElement elem;
	elem.name = name;
	elem.orient = ORIENT_NONE;
	elem.has_color = false;
	elem.color = default_color();

	for (const struct rxml_node *ch = el_node->children; ch; ch = ch->next) {
		if (node_is(ch, "orientation")) {
			elem.orient = orientation_add(elem.orient, parse_orientation_node(ch));
		} else if (node_is(ch, "color")) {
			LayColor c;
			if (parse_color_node(ch, &c)) {
				elem.has_color = true;
				elem.color = c;
			}
		} else if (node_is(ch, "rect") || node_is(ch, "image")) {
			if (!component_matches_default_state(node_attrib_ci(ch, "state")))
				continue;
			bool is_img = node_is(ch, "image");
			LayComponent comp;
			comp.kind = is_img ? COMP_IMAGE : COMP_RECT;
			comp.has_bounds = false;
			comp.bounds.x = 0.0f;
			comp.bounds.y = 0.0f;
			comp.bounds.width = 1.0f;
			comp.bounds.height = 1.0f;
			comp.color = default_color();
			comp.orient = ORIENT_NONE;

			if (is_img) {
				const char *f = node_attrib_ci(ch, "file");
				const char *af = node_attrib_ci(ch, "alphafile");
				if (!f || !f[0])
					continue;
				comp.file = f;
				if (af && af[0])
					comp.alphafile = af;
			}

			bool bad_bounds = false;
			for (const struct rxml_node *sub = ch->children; sub; sub = sub->next) {
				if (node_is(sub, "bounds")) {
					if (!parse_bounds_node(sub, &comp.bounds)) {
						bad_bounds = true;
						break;
					}
					comp.has_bounds = true;
				} else if (node_is(sub, "color")) {
					LayColor c;
					if (parse_color_node(sub, &c))
						comp.color = c;
				} else if (node_is(sub, "orientation")) {
					comp.orient = orientation_add(comp.orient, parse_orientation_node(sub));
				}
			}
			if (!bad_bounds)
				elem.components.push_back(comp);
		}
	}

	if (!elem.components.empty())
		s_elements.push_back(elem);
}

struct RawViewItem
{
	LayItemTag tag;
	std::string element_ref;
	std::string layer_name;
	bool explicit_blend;
	unsigned blend;
	bool has_bounds;
	LayRect bounds;
	LayColor color;
	unsigned orient;
	size_t doc_pos;
};

struct RawViewState
{
	bool has_primary_screen;
	bool primary_screen_explicit_idx0;
	bool screen_blend_add;
	LayRect screen_bounds;
	size_t screen_doc_pos;
	std::vector<RawViewItem> items;
};

struct BoundsTransform
{
	bool active;
	float sx;
	float sy;
	float tx;
	float ty;
};

static LayRect apply_bounds_transform(const LayRect &r, const BoundsTransform &xf)
{
	if (!xf.active)
		return r;
	LayRect out;
	out.x = xf.tx + r.x * xf.sx;
	out.y = xf.ty + r.y * xf.sy;
	out.width = r.width * xf.sx;
	out.height = r.height * xf.sy;
	return out;
}

static bool parse_blend_attr(const char *s, unsigned *out)
{
	if (!s)
		return false;
	std::string t = trim_ascii(s);
	if (str_ieq(t.c_str(), "alpha")) {
		*out = RETRO_VIDEO_SCREEN_BLEND_ALPHA;
		return true;
	}
	if (str_ieq(t.c_str(), "add")) {
		*out = RETRO_VIDEO_SCREEN_BLEND_ADD;
		return true;
	}
	if (str_ieq(t.c_str(), "multiply")) {
		*out = RETRO_VIDEO_SCREEN_BLEND_MULTIPLY;
		return true;
	}
	if (str_ieq(t.c_str(), "none")) {
		*out = RETRO_VIDEO_SCREEN_BLEND_NONE;
		return true;
	}
	return false;
}

static bool parse_item_tag(const struct rxml_node *n, LayItemTag *out)
{
	if (node_is(n, "backdrop")) { *out = TAG_BACKDROP; return true; }
	if (node_is(n, "overlay"))  { *out = TAG_OVERLAY;  return true; }
	if (node_is(n, "bezel"))    { *out = TAG_BEZEL;    return true; }
	if (node_is(n, "cpanel"))   { *out = TAG_CPANEL;   return true; }
	if (node_is(n, "marquee"))  { *out = TAG_MARQUEE;  return true; }
	if (node_is(n, "element"))  { *out = TAG_ELEMENT;  return true; }
	return false;
}

struct BoundsUnion
{
	bool any;
	bool overflow;
	float min_x;
	float min_y;
	float max_x;
	float max_y;
};

static const struct rxml_node *find_bounds_child(const struct rxml_node *node)
{
	for (const struct rxml_node *sub = node->children; sub; sub = sub->next) {
		if (node_is(sub, "bounds"))
			return sub;
	}
	return NULL;
}

static void union_add_rect(BoundsUnion *u, const LayRect &r)
{
	if (!is_finite_float(r.x) || !is_finite_float(r.y) ||
	    !is_finite_float(r.width) || !is_finite_float(r.height) ||
	    r.width <= 0.0f || r.height <= 0.0f) {
		u->overflow = true;
		return;
	}
	float rx1 = r.x + r.width;
	float ry1 = r.y + r.height;
	if (!is_finite_float(rx1) || !is_finite_float(ry1)) {
		u->overflow = true;
		return;
	}
	if (!u->any) {
		u->min_x = r.x;
		u->min_y = r.y;
		u->max_x = rx1;
		u->max_y = ry1;
		u->any = true;
	} else {
		u->min_x = std::min(u->min_x, r.x);
		u->min_y = std::min(u->min_y, r.y);
		u->max_x = std::max(u->max_x, rx1);
		u->max_y = std::max(u->max_y, ry1);
	}
}

static bool compute_group_union_rec(const struct rxml_node *parent,
	const std::vector<LayGroup> &groups, std::vector<bool> *visiting,
	LayRect *out, int depth);

static void collect_union_children(const struct rxml_node *parent,
	const std::vector<LayGroup> &groups, std::vector<bool> *visiting,
	BoundsUnion *u, int depth)
{
	if (!parent || depth > kMaxGroupDepth)
		return;

	for (const struct rxml_node *n = parent->children; n; n = n->next) {
		if (node_is(n, "collection")) {
			if (parse_bool_no(node_attrib_ci(n, "visible")))
				continue;
			collect_union_children(n, groups, visiting, u, depth + 1);
			continue;
		}
		if (node_is(n, "group")) {
			if (parse_bool_no(node_attrib_ci(n, "visible")))
				continue;
			const char *ref = node_attrib_ci(n, "ref");
			if (!ref || !ref[0]) {
				collect_union_children(n, groups, visiting, u, depth + 1);
				continue;
			}
			int sub_idx = find_group_index(groups, ref);
			if (sub_idx < 0 || !groups[(size_t)sub_idx].node)
				continue;
			const struct rxml_node *bnode = find_bounds_child(n);
			if (bnode) {
				LayRect rb;
				if (parse_bounds_node(bnode, &rb))
					union_add_rect(u, rb);
				continue;
			}
			if ((*visiting)[(size_t)sub_idx])
				continue;
			const LayGroup &sub_grp = groups[(size_t)sub_idx];
			if (sub_grp.has_explicit_bounds) {
				if (sub_grp.has_bounds)
					union_add_rect(u, sub_grp.bounds);
				continue;
			}
			(*visiting)[(size_t)sub_idx] = true;
			LayRect sub_rect;
			bool got_sub = compute_group_union_rec(sub_grp.node, groups, visiting, &sub_rect, depth + 1);
			(*visiting)[(size_t)sub_idx] = false;
			if (got_sub)
				union_add_rect(u, sub_rect);
			continue;
		}

		LayItemTag tag;
		if (node_is(n, "screen") || parse_item_tag(n, &tag)) {
			const struct rxml_node *bnode = find_bounds_child(n);
			if (bnode) {
				LayRect ib;
				if (parse_bounds_node(bnode, &ib))
					union_add_rect(u, ib);
			}
		}
	}
}

static bool compute_group_union_rec(const struct rxml_node *parent,
	const std::vector<LayGroup> &groups, std::vector<bool> *visiting,
	LayRect *out, int depth)
{
	BoundsUnion u = { false, false, 0.0f, 0.0f, 0.0f, 0.0f };
	collect_union_children(parent, groups, visiting, &u, depth);
	if (!u.any || u.overflow)
		return false;
	if (!is_finite_float(u.min_x) || !is_finite_float(u.min_y) ||
	    !is_finite_float(u.max_x) || !is_finite_float(u.max_y))
		return false;
	float uw = u.max_x - u.min_x;
	float uh = u.max_y - u.min_y;
	if (!is_finite_float(uw) || !is_finite_float(uh) || uw <= 0.0f || uh <= 0.0f)
		return false;
	out->x = u.min_x;
	out->y = u.min_y;
	out->width = uw;
	out->height = uh;
	return true;
}

static void collect_view_children(const struct rxml_node *parent,
	const std::vector<LayGroup> &groups, const BoundsTransform &xf,
	RawViewState *state, int depth)
{
	if (!parent || depth > kMaxGroupDepth)
		return;

	for (const struct rxml_node *n = parent->children; n; n = n->next) {
		if (node_is(n, "collection")) {
			if (parse_bool_no(node_attrib_ci(n, "visible")))
				continue;
			collect_view_children(n, groups, xf, state, depth + 1);
			continue;
		}
		if (node_is(n, "group")) {
			if (parse_bool_no(node_attrib_ci(n, "visible")))
				continue;
			const char *ref = node_attrib_ci(n, "ref");
			if (!ref || !ref[0]) {
				collect_view_children(n, groups, xf, state, depth + 1);
				continue;
			}
			const LayGroup *grp = find_group(groups, ref);
			if (!grp || !grp->node)
				continue;
			BoundsTransform next_xf = xf;
			bool bad_xf = false;
			for (const struct rxml_node *sub = n->children; sub; sub = sub->next) {
				if (node_is(sub, "bounds")) {
					LayRect dst_rect;
					if (parse_bounds_node(sub, &dst_rect)) {
						dst_rect = apply_bounds_transform(dst_rect, xf);
						LayRect src_rect = { 0.0f, 0.0f, 1.0f, 1.0f };
						if (grp->has_bounds)
							src_rect = grp->bounds;
						if (src_rect.width > 0.0f && src_rect.height > 0.0f) {
							float sx = dst_rect.width / src_rect.width;
							float sy = dst_rect.height / src_rect.height;
							float tx = dst_rect.x - src_rect.x * sx;
							float ty = dst_rect.y - src_rect.y * sy;
							if (!is_finite_float(sx) || !is_finite_float(sy) ||
							    !is_finite_float(tx) || !is_finite_float(ty)) {
								bad_xf = true;
							} else {
								next_xf.active = true;
								next_xf.sx = sx;
								next_xf.sy = sy;
								next_xf.tx = tx;
								next_xf.ty = ty;
							}
						} else {
							bad_xf = true;
						}
					} else {
						bad_xf = true;
					}
					break;
				}
			}
			if (bad_xf)
				continue;
			collect_view_children(grp->node, groups, next_xf, state, depth + 1);
			continue;
		}
		if (node_is(n, "screen")) {
			const char *idx_attr = node_attrib_ci(n, "index");
			int scr_idx = 0;
			bool has_idx = (idx_attr != NULL);
			if (has_idx && !parse_int(idx_attr, &scr_idx))
				continue;
			if (scr_idx != 0)
				continue;

			bool is_explicit_0 = has_idx && (scr_idx == 0);
			if (state->has_primary_screen &&
			    (state->primary_screen_explicit_idx0 || !is_explicit_0))
				continue;

			LayRect sb;
			bool got_sb = false;
			for (const struct rxml_node *sub = n->children; sub; sub = sub->next) {
				if (node_is(sub, "bounds")) {
					if (parse_bounds_node(sub, &sb)) {
						sb = apply_bounds_transform(sb, xf);
						got_sb = is_finite_float(sb.x) && is_finite_float(sb.y) &&
						         is_finite_float(sb.width) && is_finite_float(sb.height) &&
						         sb.width > 0.0f && sb.height > 0.0f;
					}
					break;
				}
			}
			if (!got_sb)
				continue;

			state->has_primary_screen = true;
			state->primary_screen_explicit_idx0 = is_explicit_0;
			state->screen_bounds = sb;
			state->screen_doc_pos = state->items.size();
			const char *blend_attr = node_attrib_ci(n, "blend");
			state->screen_blend_add = (blend_attr && str_ieq(trim_ascii(blend_attr).c_str(), "add"));
			continue;
		}

		LayItemTag tag;
		if (!parse_item_tag(n, &tag))
			continue;

		const char *ref_attr = NULL;
		if (tag == TAG_ELEMENT) {
			ref_attr = node_attrib_ci(n, "ref");
			if (!ref_attr || !ref_attr[0])
				ref_attr = node_attrib_ci(n, "element");
			if (!ref_attr || !ref_attr[0])
				ref_attr = node_attrib_ci(n, "name");
		} else {
			ref_attr = node_attrib_ci(n, "element");
			if (!ref_attr || !ref_attr[0])
				ref_attr = node_attrib_ci(n, "ref");
		}
		if (!ref_attr || !ref_attr[0])
			continue;

		RawViewItem item;
		item.tag = tag;
		item.element_ref = ref_attr;
		const char *disp_name = node_attrib_ci(n, "name");
		if (!disp_name || !disp_name[0])
			disp_name = node_attrib_ci(n, "id");
		item.layer_name = (disp_name && disp_name[0]) ? disp_name : item.element_ref;

		unsigned exp_blend = RETRO_VIDEO_SCREEN_BLEND_ALPHA;
		item.explicit_blend = parse_blend_attr(node_attrib_ci(n, "blend"), &exp_blend);
		item.blend = exp_blend;
		item.has_bounds = false;
		item.color = default_color();
		item.orient = ORIENT_NONE;
		item.doc_pos = state->items.size();

		bool bad_bounds = false;
		for (const struct rxml_node *sub = n->children; sub; sub = sub->next) {
			if (node_is(sub, "bounds")) {
				if (!parse_bounds_node(sub, &item.bounds)) {
					bad_bounds = true;
					break;
				}
				item.bounds = apply_bounds_transform(item.bounds, xf);
				item.has_bounds = is_finite_float(item.bounds.x) && is_finite_float(item.bounds.y) &&
				                  is_finite_float(item.bounds.width) && is_finite_float(item.bounds.height) &&
				                  item.bounds.width > 0.0f && item.bounds.height > 0.0f;
			} else if (node_is(sub, "color")) {
				LayColor c;
				if (parse_color_node(sub, &c))
					item.color = c;
			} else if (node_is(sub, "orientation")) {
				item.orient = orientation_add(item.orient, parse_orientation_node(sub));
			}
		}

		if (bad_bounds || !item.has_bounds) {
			artwork_log(RETRO_LOG_WARN,
				"[FBNeo Artwork] skipping item '%s': missing or invalid bounds\n",
				item.element_ref.c_str());
			continue;
		}
		if (!find_element(item.element_ref)) {
			artwork_log(RETRO_LOG_WARN,
				"[FBNeo Artwork] skipping item '%s': referenced element not found\n",
				item.element_ref.c_str());
			continue;
		}
		state->items.push_back(item);
	}
}

static void parse_view_node(const struct rxml_node *view_node,
	const std::vector<LayGroup> &groups, unsigned max_slots, unsigned view_num)
{
	const char *vname = node_attrib_ci(view_node, "name");
	std::string view_name;
	if (vname && vname[0]) {
		view_name = vname;
	} else {
		char buf[32];
		snprintf(buf, sizeof(buf), "View %u", view_num + 1u);
		view_name = buf;
	}

	RawViewState raw;
	raw.has_primary_screen = false;
	raw.primary_screen_explicit_idx0 = false;
	raw.screen_blend_add = false;
	raw.screen_doc_pos = 0;

	BoundsTransform id_xf = { false, 1.0f, 1.0f, 0.0f, 0.0f };
	collect_view_children(view_node, groups, id_xf, &raw, 0);

	if (!raw.has_primary_screen || raw.screen_bounds.width <= 0.0f || raw.screen_bounds.height <= 0.0f) {
		artwork_log(RETRO_LOG_WARN,
			"[FBNeo Artwork] skipping view '%s': missing valid <screen> bounds\n",
			view_name.c_str());
		return;
	}

	LayView view;
	view.name = view_name;

	const float sx = raw.screen_bounds.x;
	const float sy = raw.screen_bounds.y;
	const float sw = raw.screen_bounds.width;
	const float sh = raw.screen_bounds.height;

	for (size_t i = 0; i < raw.items.size(); i++) {
		const RawViewItem &r = raw.items[i];
		float nx = (r.bounds.x - sx) / sw;
		float ny = (r.bounds.y - sy) / sh;
		float nw = r.bounds.width / sw;
		float nh = r.bounds.height / sh;

		if (!is_finite_float(nx) || !is_finite_float(ny) ||
		    !is_finite_float(nw) || !is_finite_float(nh) ||
		    nw <= 0.0f || nh <= 0.0f ||
		    nx < -kBoundsLimit || nx > kBoundsLimit ||
		    ny < -kBoundsLimit || ny > kBoundsLimit ||
		    nw > kBoundsLimit || nh > kBoundsLimit) {
			artwork_log(RETRO_LOG_WARN,
				"[FBNeo Artwork] view '%s': skipping item '%s' with out-of-range bounds (%g,%g,%g,%g)\n",
				view_name.c_str(), r.element_ref.c_str(), nx, ny, nw, nh);
			continue;
		}

		if (view.items.size() >= max_slots) {
			artwork_log(RETRO_LOG_WARN,
				"[FBNeo Artwork] view '%s': exceeded %u-layer cap, ignoring extra items\n",
				view_name.c_str(), max_slots);
			break;
		}

		LayViewItem item;
		item.element_ref = r.element_ref;
		item.layer_name = r.layer_name;
		item.x = nx;
		item.y = ny;
		item.width = nw;
		item.height = nh;
		item.color = r.color;
		item.orient = r.orient;
		item.has_cutout = false;
		item.global_slot = -1;

		bool pre_screen = (r.doc_pos < raw.screen_doc_pos);
		if (r.explicit_blend) {
			item.blend = r.blend;
		} else if (r.tag == TAG_BACKDROP) {
			item.blend = RETRO_VIDEO_SCREEN_BLEND_ADD;
		} else if (r.tag == TAG_OVERLAY) {
			item.blend = RETRO_VIDEO_SCREEN_BLEND_MULTIPLY;
		} else if (r.tag == TAG_BEZEL || r.tag == TAG_CPANEL || r.tag == TAG_MARQUEE) {
			item.blend = RETRO_VIDEO_SCREEN_BLEND_ALPHA;
		} else {
			// MAME v2.2 <element> without explicit blend=
			if (pre_screen) {
				if (raw.screen_blend_add) {
					item.blend = RETRO_VIDEO_SCREEN_BLEND_ADD;
				} else {
					item.blend = RETRO_VIDEO_SCREEN_BLEND_ALPHA;
					item.has_cutout = true;
				}
			} else {
				item.blend = RETRO_VIDEO_SCREEN_BLEND_ALPHA;
			}
		}

		unsigned doc_idx = (unsigned)view.items.size();
		if (item.blend == RETRO_VIDEO_SCREEN_BLEND_MULTIPLY || r.tag == TAG_OVERLAY)
			item.z = 10u + doc_idx;
		else if (r.tag == TAG_BEZEL || r.tag == TAG_CPANEL || r.tag == TAG_MARQUEE)
			item.z = 30u + doc_idx;
		else
			item.z = 20u + doc_idx;

		view.items.push_back(item);
	}

	s_views.push_back(view);
}

struct SlotKey
{
	std::string elem_ref;
	unsigned occ;
};

static void assign_stable_slots(unsigned max_slots)
{
	std::vector<SlotKey> keys;

	for (size_t v = 0; v < s_views.size(); v++) {
		std::vector<std::pair<std::string, unsigned> > counts;
		for (size_t i = 0; i < s_views[v].items.size(); i++) {
			LayViewItem &item = s_views[v].items[i];
			unsigned occ = 0;
			bool found_cnt = false;
			for (size_t c = 0; c < counts.size(); c++) {
				if (str_ieq(counts[c].first.c_str(), item.element_ref.c_str())) {
					occ = counts[c].second++;
					found_cnt = true;
					break;
				}
			}
			if (!found_cnt)
				counts.push_back(std::make_pair(item.element_ref, 1u));

			int assigned = -1;
			for (size_t k = 0; k < keys.size(); k++) {
				if (keys[k].occ == occ &&
				    str_ieq(keys[k].elem_ref.c_str(), item.element_ref.c_str())) {
					assigned = (int)k;
					break;
				}
			}
			if (assigned < 0 && keys.size() < max_slots) {
				assigned = (int)keys.size();
				SlotKey sk;
				sk.elem_ref = item.element_ref;
				sk.occ = occ;
				keys.push_back(sk);
			}
			item.global_slot = assigned;
		}
	}

	s_slots.clear();
	s_slots.resize(keys.size());
	for (size_t i = 0; i < s_slots.size(); i++) {
		memset(&s_slots[i].layer, 0, sizeof(s_slots[i].layer));
		s_slots[i].layer.slot = (unsigned)i;
		s_slots[i].layer.active = false;
		s_slots[i].layer.pixels = NULL;
		s_slots[i].layer.generation = 0;
	}
}

static int select_auto_view_index(void)
{
	if (s_views.empty())
		return -1;
	for (size_t i = 0; i < s_views.size(); i++) {
		if (!s_views[i].items.empty() && !str_contains_ci(s_views[i].name, "cocktail"))
			return (int)i;
	}
	for (size_t i = 0; i < s_views.size(); i++) {
		if (!str_contains_ci(s_views[i].name, "cocktail"))
			return (int)i;
	}
	return 0;
}

static bool decode_png_rgba8(unzFile cached_uf, const std::string &rel_path,
	std::vector<uint8_t> *out_rgba, unsigned *out_w, unsigned *out_h)
{
	std::vector<uint8_t> png_bytes;
	if (!read_active_pack_file(cached_uf, rel_path, &png_bytes) || png_bytes.empty()) {
		artwork_log(RETRO_LOG_WARN, "[FBNeo Artwork] failed to read PNG '%s'\n", rel_path.c_str());
		return false;
	}

	SpngCtxGuard cg(spng_ctx_new(0));
	if (!cg.ctx)
		return false;

	if (spng_set_png_buffer(cg.ctx, &png_bytes[0], png_bytes.size()) != 0)
		return false;
	spng_set_image_limits(cg.ctx, kMaxImageDim, kMaxImageDim);

	struct spng_ihdr ihdr;
	if (spng_get_ihdr(cg.ctx, &ihdr) != 0) {
		artwork_log(RETRO_LOG_WARN, "[FBNeo Artwork] invalid PNG header in '%s'\n", rel_path.c_str());
		return false;
	}
	if (ihdr.width == 0 || ihdr.height == 0 ||
	    ihdr.width > kMaxImageDim || ihdr.height > kMaxImageDim) {
		artwork_log(RETRO_LOG_WARN,
			"[FBNeo Artwork] rejecting '%s': dimensions %ux%u exceed %ux%u limit\n",
			rel_path.c_str(), ihdr.width, ihdr.height, kMaxImageDim, kMaxImageDim);
		return false;
	}

	size_t out_size = 0;
	if (spng_decoded_image_size(cg.ctx, SPNG_FMT_RGBA8, &out_size) != 0 ||
	    out_size != (size_t)ihdr.width * ihdr.height * 4u) {
		artwork_log(RETRO_LOG_WARN, "[FBNeo Artwork] failed sizing PNG '%s'\n", rel_path.c_str());
		return false;
	}

	out_rgba->resize(out_size);
	int r = spng_decode_image(cg.ctx, &(*out_rgba)[0], out_size, SPNG_FMT_RGBA8, SPNG_DECODE_TRNS);
	if (r != 0) {
		artwork_log(RETRO_LOG_WARN,
			"[FBNeo Artwork] failed decoding PNG '%s' (%s)\n",
			rel_path.c_str(), spng_strerror(r));
		out_rgba->clear();
		return false;
	}

	*out_w = ihdr.width;
	*out_h = ihdr.height;
	return true;
}

static bool load_component_image_rgba8(unzFile cached_uf, const LayComponent &comp,
	std::vector<uint8_t> *out_rgba, unsigned *out_w, unsigned *out_h)
{
	std::vector<uint8_t> rgba;
	unsigned w = 0, h = 0;
	if (!decode_png_rgba8(cached_uf, comp.file, &rgba, &w, &h))
		return false;

	if (!comp.alphafile.empty()) {
		std::vector<uint8_t> alpha_rgba;
		unsigned aw = 0, ah = 0;
		if (!decode_png_rgba8(cached_uf, comp.alphafile, &alpha_rgba, &aw, &ah))
			return false;
		if (aw == w && ah == h) {
			for (size_t i = 0; i < (size_t)w * h; i++)
				rgba[i * 4 + 3] = alpha_rgba[i * 4 + 0];
		} else {
			for (unsigned y = 0; y < h; y++) {
				unsigned ay = (y * ah) / h;
				for (unsigned x = 0; x < w; x++) {
					unsigned ax = (x * aw) / w;
					rgba[((size_t)y * w + x) * 4 + 3] =
						alpha_rgba[((size_t)ay * aw + ax) * 4 + 0];
				}
			}
		}
	}

	apply_orientation_rgba(rgba, w, h, comp.orient, out_rgba, out_w, out_h);
	return true;
}

static void tint_rgba8(std::vector<uint8_t> *rgba, const LayColor &c)
{
	bool do_rgb = (c.r < 0.9999f || c.g < 0.9999f || c.b < 0.9999f);
	bool zero_a = (c.a <= 0.0f);
	if (!do_rgb && !zero_a)
		return;

	size_t n = rgba->size() / 4;
	for (size_t i = 0; i < n; i++) {
		if (do_rgb) {
			(*rgba)[i * 4 + 0] = clamp_u8_round((*rgba)[i * 4 + 0] * c.r);
			(*rgba)[i * 4 + 1] = clamp_u8_round((*rgba)[i * 4 + 1] * c.g);
			(*rgba)[i * 4 + 2] = clamp_u8_round((*rgba)[i * 4 + 2] * c.b);
		}
		if (zero_a)
			(*rgba)[i * 4 + 3] = 0;
	}
}

static void blend_straight_rgba(uint8_t *dst, uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa)
{
	if (sa == 0)
		return;
	if (sa == 255 || dst[3] == 0) {
		dst[0] = sr;
		dst[1] = sg;
		dst[2] = sb;
		dst[3] = sa;
		return;
	}
	float fs = sa / 255.0f;
	float fd = dst[3] / 255.0f;
	float fo = fs + fd * (1.0f - fs);
	if (fo <= 0.0f) {
		dst[0] = dst[1] = dst[2] = dst[3] = 0;
		return;
	}
	float inv = 1.0f / fo;
	dst[0] = clamp_u8_round((sr * fs + dst[0] * fd * (1.0f - fs)) * inv);
	dst[1] = clamp_u8_round((sg * fs + dst[1] * fd * (1.0f - fs)) * inv);
	dst[2] = clamp_u8_round((sb * fs + dst[2] * fd * (1.0f - fs)) * inv);
	dst[3] = clamp_u8_round(fo * 255.0f);
}

static void upscale_nearest_rgba(const std::vector<uint8_t> &src, unsigned sw, unsigned sh,
	std::vector<uint8_t> *dst, unsigned dw, unsigned dh)
{
	dst->resize((size_t)dw * dh * 4);
	for (unsigned y = 0; y < dh; y++) {
		unsigned sy = (y * sh) / dh;
		for (unsigned x = 0; x < dw; x++) {
			unsigned sx = (x * sw) / dw;
			size_t si = ((size_t)sy * sw + sx) * 4;
			size_t di = ((size_t)y * dw + x) * 4;
			(*dst)[di + 0] = src[si + 0];
			(*dst)[di + 1] = src[si + 1];
			(*dst)[di + 2] = src[si + 2];
			(*dst)[di + 3] = src[si + 3];
		}
	}
}

static bool apply_screen_cutout(std::vector<uint8_t> *rgba, unsigned *w, unsigned *h,
	const LayViewItem &item)
{
	float ox0 = std::max(0.0f, item.x);
	float oy0 = std::max(0.0f, item.y);
	float ox1 = std::min(1.0f, item.x + item.width);
	float oy1 = std::min(1.0f, item.y + item.height);
	if (ox0 >= ox1 || oy0 >= oy1)
		return false;

	if (*w < 64u || *h < 64u) {
		unsigned nw = std::max(*w, 256u);
		unsigned nh = std::max(*h, 256u);
		std::vector<uint8_t> up;
		upscale_nearest_rgba(*rgba, *w, *h, &up, nw, nh);
		rgba->swap(up);
		*w = nw;
		*h = nh;
	}

	float u0 = (ox0 - item.x) / item.width;
	float u1 = (ox1 - item.x) / item.width;
	float v0 = (oy0 - item.y) / item.height;
	float v1 = (oy1 - item.y) / item.height;

	int px0 = round_clamped_int(u0 * (*w), 0, (int)*w);
	int px1 = round_clamped_int(u1 * (*w), 0, (int)*w);
	int py0 = round_clamped_int(v0 * (*h), 0, (int)*h);
	int py1 = round_clamped_int(v1 * (*h), 0, (int)*h);
	if (px0 >= px1 || py0 >= py1)
		return false;

	for (int y = py0; y < py1; y++) {
		for (int x = px0; x < px1; x++)
			(*rgba)[((size_t)y * (*w) + (size_t)x) * 4 + 3] = 0;
	}
	return true;
}

struct DecodedComp
{
	std::vector<uint8_t> rgba;
	unsigned w;
	unsigned h;
};

static bool decode_item_pixels(unzFile cached_uf, const LayViewItem &item,
	std::vector<UINT32> *out_pixels, unsigned *out_w, unsigned *out_h, unsigned *out_fmt)
{
	const LayElement *elem = find_element(item.element_ref);
	if (!elem || elem->components.empty())
		return false;

	std::vector<uint8_t> rgba;
	unsigned w = 0, h = 0;

	if (elem->components.size() == 1 && elem->components[0].kind == COMP_RECT) {
		const LayComponent &comp = elem->components[0];
		LayColor c = elem->has_color ? combine_colors(comp.color, elem->color) : comp.color;
		c.r *= item.color.r;
		c.g *= item.color.g;
		c.b *= item.color.b;
		if (item.color.a <= 0.0f)
			c.a = 0.0f;

		w = 1;
		h = 1;
		rgba.resize(4);
		rgba[0] = clamp_u8_round(c.r * 255.0f);
		rgba[1] = clamp_u8_round(c.g * 255.0f);
		rgba[2] = clamp_u8_round(c.b * 255.0f);
		rgba[3] = clamp_u8_round(c.a * 255.0f);
	} else if (elem->components.size() == 1 && elem->components[0].kind == COMP_IMAGE) {
		const LayComponent &comp = elem->components[0];
		std::vector<uint8_t> img_rgba;
		unsigned iw = 0, ih = 0;
		if (!load_component_image_rgba8(cached_uf, comp, &img_rgba, &iw, &ih))
			return false;

		LayColor c = elem->has_color ? combine_colors(comp.color, elem->color) : comp.color;
		float elem_alpha = c.a;
		c.r *= item.color.r;
		c.g *= item.color.g;
		c.b *= item.color.b;
		c.a = (item.color.a <= 0.0f) ? 0.0f : elem_alpha;

		if (elem_alpha < 0.9999f) {
			for (size_t i = 0; i < (size_t)iw * ih; i++)
				img_rgba[i * 4 + 3] = clamp_u8_round(img_rgba[i * 4 + 3] * elem_alpha);
		}
		tint_rgba8(&img_rgba, c);

		unsigned combined_orient = orientation_add(elem->orient, item.orient);
		apply_orientation_rgba(img_rgba, iw, ih, combined_orient, &rgba, &w, &h);
	} else {
		// Multi-component element: compute union bounds and composite onto RGBA canvas
		float min_x = elem->components[0].bounds.x;
		float min_y = elem->components[0].bounds.y;
		float max_x = elem->components[0].bounds.x + elem->components[0].bounds.width;
		float max_y = elem->components[0].bounds.y + elem->components[0].bounds.height;
		for (size_t i = 1; i < elem->components.size(); i++) {
			const LayRect &r = elem->components[i].bounds;
			min_x = std::min(min_x, r.x);
			min_y = std::min(min_y, r.y);
			max_x = std::max(max_x, r.x + r.width);
			max_y = std::max(max_y, r.y + r.height);
		}
		float uw = max_x - min_x;
		float uh = max_y - min_y;
		if (!is_finite_float(uw) || !is_finite_float(uh) || uw <= 0.0f || uh <= 0.0f)
			return false;

		std::vector<DecodedComp> comp_imgs(elem->components.size());
		bool has_image = false;
		unsigned canvas_w = 256;
		unsigned canvas_h = 256;

		for (size_t i = 0; i < elem->components.size(); i++) {
			if (elem->components[i].kind != COMP_IMAGE)
				continue;
			has_image = true;
			if (!load_component_image_rgba8(cached_uf, elem->components[i],
			        &comp_imgs[i].rgba, &comp_imgs[i].w, &comp_imgs[i].h))
				return false;
			float sx = uw / elem->components[i].bounds.width;
			float sy = uh / elem->components[i].bounds.height;
			float raw_w = is_finite_float(sx) ? ((float)comp_imgs[i].w * sx) : (float)kMaxImageDim;
			float raw_h = is_finite_float(sy) ? ((float)comp_imgs[i].h * sy) : (float)kMaxImageDim;
			unsigned est_w = (unsigned)round_clamped_int(raw_w, 1, (int)kMaxImageDim);
			unsigned est_h = (unsigned)round_clamped_int(raw_h, 1, (int)kMaxImageDim);
			canvas_w = std::max(canvas_w, est_w);
			canvas_h = std::max(canvas_h, est_h);
		}
		if (!has_image) {
			canvas_w = 256;
			canvas_h = 256;
		}

		std::vector<uint8_t> canvas((size_t)canvas_w * canvas_h * 4u, 0);
		for (size_t i = 0; i < elem->components.size(); i++) {
			const LayComponent &comp = elem->components[i];
			float nx0 = (comp.bounds.x - min_x) / uw;
			float ny0 = (comp.bounds.y - min_y) / uh;
			float nx1 = (comp.bounds.x + comp.bounds.width - min_x) / uw;
			float ny1 = (comp.bounds.y + comp.bounds.height - min_y) / uh;

			int x0 = round_clamped_int(nx0 * canvas_w, 0, (int)canvas_w);
			int y0 = round_clamped_int(ny0 * canvas_h, 0, (int)canvas_h);
			int x1 = round_clamped_int(nx1 * canvas_w, 0, (int)canvas_w);
			int y1 = round_clamped_int(ny1 * canvas_h, 0, (int)canvas_h);
			if (x0 >= x1 || y0 >= y1)
				continue;

			if (comp.kind == COMP_RECT) {
				uint8_t sr = clamp_u8_round(comp.color.r * 255.0f);
				uint8_t sg = clamp_u8_round(comp.color.g * 255.0f);
				uint8_t sb = clamp_u8_round(comp.color.b * 255.0f);
				uint8_t sa = clamp_u8_round(comp.color.a * 255.0f);
				for (int y = y0; y < y1; y++) {
					for (int x = x0; x < x1; x++) {
						uint8_t *dst = &canvas[((size_t)y * canvas_w + (size_t)x) * 4];
						blend_straight_rgba(dst, sr, sg, sb, sa);
					}
				}
			} else {
				const DecodedComp &ci = comp_imgs[i];
				unsigned cw_box = (unsigned)(x1 - x0);
				unsigned ch_box = (unsigned)(y1 - y0);
				for (int y = y0; y < y1; y++) {
					unsigned sy_img = ((unsigned)(y - y0) * ci.h) / ch_box;
					for (int x = x0; x < x1; x++) {
						unsigned sx_img = ((unsigned)(x - x0) * ci.w) / cw_box;
						size_t si = ((size_t)sy_img * ci.w + sx_img) * 4;
						uint8_t sr = clamp_u8_round(ci.rgba[si + 0] * comp.color.r);
						uint8_t sg = clamp_u8_round(ci.rgba[si + 1] * comp.color.g);
						uint8_t sb = clamp_u8_round(ci.rgba[si + 2] * comp.color.b);
						uint8_t sa = clamp_u8_round(ci.rgba[si + 3] * comp.color.a);
						uint8_t *dst = &canvas[((size_t)y * canvas_w + (size_t)x) * 4];
						blend_straight_rgba(dst, sr, sg, sb, sa);
					}
				}
			}
		}

		LayColor tint = elem->has_color ? combine_colors(elem->color, item.color) : item.color;
		if (elem->has_color && elem->color.a < 0.9999f) {
			for (size_t i = 0; i < (size_t)canvas_w * canvas_h; i++)
				canvas[i * 4 + 3] = clamp_u8_round(canvas[i * 4 + 3] * elem->color.a);
		}
		tint_rgba8(&canvas, tint);

		unsigned combined_orient = orientation_add(elem->orient, item.orient);
		apply_orientation_rgba(canvas, canvas_w, canvas_h, combined_orient, &rgba, &w, &h);
	}

	bool punched_cutout = false;
	if (item.has_cutout)
		punched_cutout = apply_screen_cutout(&rgba, &w, &h, item);

	bool has_alpha_lt_255 = punched_cutout;
	if (!has_alpha_lt_255) {
		size_t n = (size_t)w * h;
		for (size_t i = 0; i < n; i++) {
			if (rgba[i * 4 + 3] < 255) {
				has_alpha_lt_255 = true;
				break;
			}
		}
	}

	unsigned fmt = RETRO_PIXEL_FORMAT_XRGB8888;
	if (item.blend == RETRO_VIDEO_SCREEN_BLEND_ALPHA)
		fmt = RETRO_VIDEO_SCREEN_FORMAT_ARGB8888;
	else if (item.blend == RETRO_VIDEO_SCREEN_BLEND_NONE)
		fmt = RETRO_PIXEL_FORMAT_XRGB8888;
	else if (has_alpha_lt_255)
		fmt = RETRO_VIDEO_SCREEN_FORMAT_ARGB8888;

	size_t n = (size_t)w * h;
	out_pixels->resize(n);
	if (fmt == RETRO_VIDEO_SCREEN_FORMAT_ARGB8888) {
		for (size_t i = 0; i < n; i++) {
			(*out_pixels)[i] =
				((UINT32)rgba[i * 4 + 3] << 24) |
				((UINT32)rgba[i * 4 + 0] << 16) |
				((UINT32)rgba[i * 4 + 1] << 8)  |
				((UINT32)rgba[i * 4 + 2]);
		}
	} else {
		for (size_t i = 0; i < n; i++) {
			(*out_pixels)[i] =
				((UINT32)rgba[i * 4 + 0] << 16) |
				((UINT32)rgba[i * 4 + 1] << 8)  |
				((UINT32)rgba[i * 4 + 2]);
		}
	}

	*out_w = w;
	*out_h = h;
	*out_fmt = fmt;
	return true;
}

static std::string make_pixel_signature(const LayViewItem &item)
{
	char buf[256];
	int zero_a = (item.color.a <= 0.0f) ? 1 : 0;
	if (item.has_cutout) {
		snprintf(buf, sizeof(buf), "|o=%u|rgb=%.4f,%.4f,%.4f|za=%d|b=%u|cut=%.5f,%.5f,%.5f,%.5f",
			item.orient,
			item.color.r, item.color.g, item.color.b, zero_a,
			item.blend, item.x, item.y, item.width, item.height);
	} else {
		snprintf(buf, sizeof(buf), "|o=%u|rgb=%.4f,%.4f,%.4f|za=%d|b=%u",
			item.orient,
			item.color.r, item.color.g, item.color.b, zero_a,
			item.blend);
	}
	return item.element_ref + buf;
}

static void clear_slot_layer(LaySlotState &s)
{
	std::vector<UINT32>().swap(s.pixel_buf);
	s.pixel_sig.clear();
	s.layer.active = false;
	s.layer.name[0] = '\0';
	s.layer.blend = RETRO_VIDEO_SCREEN_BLEND_ALPHA;
	s.layer.z = 0;
	s.layer.x = 0.0f;
	s.layer.y = 0.0f;
	s.layer.width = 0.0f;
	s.layer.height = 0.0f;
	s.layer.opacity = 0.0f;
	s.layer.img_w = 0;
	s.layer.img_h = 0;
	s.layer.format = RETRO_PIXEL_FORMAT_XRGB8888;
	s.layer.pixels = NULL;
}

static void deactivate_all_slots(void)
{
	for (size_t i = 0; i < s_slots.size(); i++)
		clear_slot_layer(s_slots[i]);
}

static void activate_view(int view_idx)
{
	s_view_activated = true;
	s_active_view_idx = view_idx;

	if (view_idx < 0 || (size_t)view_idx >= s_views.size() || s_slots.empty()) {
		deactivate_all_slots();
		return;
	}

	const LayView &view = s_views[(size_t)view_idx];
	std::vector<int> slot_for_item(view.items.size(), -1);
	std::vector<bool> slot_used(s_slots.size(), false);

	// Pass 1: assign items with global stable slots
	for (size_t i = 0; i < view.items.size(); i++) {
		int gs = view.items[i].global_slot;
		if (gs >= 0 && (size_t)gs < s_slots.size() && !slot_used[(size_t)gs]) {
			slot_for_item[i] = gs;
			slot_used[(size_t)gs] = true;
		}
	}

	// Pass 2: items beyond max_slots reuse the first absent slot
	for (size_t i = 0; i < view.items.size(); i++) {
		if (slot_for_item[i] >= 0)
			continue;
		for (size_t s = 0; s < s_slots.size(); s++) {
			if (!slot_used[s]) {
				slot_for_item[i] = (int)s;
				slot_used[s] = true;
				artwork_log(RETRO_LOG_INFO,
					"[FBNeo Artwork] view '%s': item '%s' reusing absent slot %u\n",
					view.name.c_str(), view.items[i].element_ref.c_str(), (unsigned)s);
				break;
			}
		}
	}

	// Clear unused slots first so previous view buffers are freed before decoding new ones
	for (size_t s = 0; s < s_slots.size(); s++) {
		if (!slot_used[s])
			clear_slot_layer(s_slots[s]);
	}

	UnzFileGuard ufg(s_pack_is_zip && !s_pack_path.empty() ? unzOpen(s_pack_path.c_str()) : NULL);

	for (size_t i = 0; i < view.items.size(); i++) {
		int slot_idx = slot_for_item[i];
		if (slot_idx < 0)
			continue;
		const LayViewItem &item = view.items[i];
		LaySlotState &st = s_slots[(size_t)slot_idx];
		std::string sig = make_pixel_signature(item);

		if (st.pixel_buf.empty() || st.pixel_sig != sig) {
			std::vector<UINT32> decoded;
			unsigned dw = 0, dh = 0, dfmt = 0;
			if (!decode_item_pixels(ufg.uf, item, &decoded, &dw, &dh, &dfmt)) {
				clear_slot_layer(st);
				continue;
			}
			st.pixel_buf.swap(decoded);
			st.pixel_sig = sig;
			st.layer.img_w = dw;
			st.layer.img_h = dh;
			st.layer.format = dfmt;
			st.layer.pixels = st.pixel_buf.empty() ? NULL : &st.pixel_buf[0];
			st.layer.generation++;
		}

		st.layer.active = true;
		st.layer.slot = (unsigned)slot_idx;
		snprintf(st.layer.name, sizeof(st.layer.name), "%s", item.layer_name.c_str());
		st.layer.blend = item.blend;
		st.layer.z = item.z;
		st.layer.x = item.x;
		st.layer.y = item.y;
		st.layer.width = item.width;
		st.layer.height = item.height;
		st.layer.opacity = (item.color.a > 0.0f && item.color.a < 0.9999f) ? item.color.a : 0.0f;
	}
}

static void ensure_activated(void)
{
	if (!s_enabled || s_view_activated || s_views.empty())
		return;
	activate_view(s_auto_view_idx);
}

struct PackCandidate
{
	std::string path;
	bool is_zip;
};

} // namespace

void retro_artwork_reset(void)
{
	s_pack_path.clear();
	s_lay_subdir.clear();
	s_pack_is_zip = false;
	std::vector<LayElement>().swap(s_elements);
	std::vector<LayView>().swap(s_views);
	std::vector<LaySlotState>().swap(s_slots);
	s_enabled = true;
	s_view_activated = false;
	s_active_view_idx = -1;
	s_auto_view_idx = 0;
	std::vector<std::string>().swap(s_view_opt_values);
	memset(&s_view_opt_def, 0, sizeof(s_view_opt_def));
}

void retro_artwork_discover(const char *system_dir, const char *rom_name,
	const char *parent_name, unsigned max_slots)
{
	retro_artwork_reset();

	if (!system_dir || !system_dir[0] || !rom_name || !rom_name[0])
		return;

	std::string art_dir = strip_trailing_slashes(system_dir);
	art_dir += PATH_DEFAULT_SLASH_C();
	art_dir += "fbneo";
	art_dir += PATH_DEFAULT_SLASH_C();
	art_dir += "artwork";

	std::vector<PackCandidate> candidates;
	{
		PackCandidate c;
		c.path = art_dir + PATH_DEFAULT_SLASH_C() + rom_name + ".zip";
		c.is_zip = true;
		candidates.push_back(c);

		c.path = art_dir + PATH_DEFAULT_SLASH_C() + rom_name;
		c.is_zip = false;
		candidates.push_back(c);

		if (parent_name && parent_name[0] && strcmp(parent_name, rom_name) != 0) {
			c.path = art_dir + PATH_DEFAULT_SLASH_C() + parent_name + ".zip";
			c.is_zip = true;
			candidates.push_back(c);

			c.path = art_dir + PATH_DEFAULT_SLASH_C() + parent_name;
			c.is_zip = false;
			candidates.push_back(c);
		}
	}

	std::string lay_xml;
	for (size_t i = 0; i < candidates.size(); i++) {
		std::string subdir;
		bool ok = candidates[i].is_zip
			? find_lay_in_zip(candidates[i].path, rom_name, parent_name, &lay_xml, &subdir)
			: find_lay_in_dir(candidates[i].path, rom_name, parent_name, &lay_xml);
		if (ok) {
			s_pack_path = candidates[i].path;
			s_pack_is_zip = candidates[i].is_zip;
			s_lay_subdir = subdir;
			break;
		}
	}

	if (s_pack_path.empty() || lay_xml.empty()) {
		retro_artwork_reset();
		return;
	}

	RxmlDocGuard doc(rxml_load_document_string_opts(lay_xml.c_str(), RXML_OPT_STRICT_EOF, NULL));
	struct rxml_node *root = doc.doc ? rxml_root_node(doc.doc) : NULL;
	if (!root || !node_is(root, "mamelayout")) {
		artwork_log(RETRO_LOG_WARN,
			"[FBNeo Artwork] failed to parse .lay XML in '%s'\n", s_pack_path.c_str());
		retro_artwork_reset();
		return;
	}

	std::vector<LayGroup> groups;
	for (const struct rxml_node *n = root->children; n; n = n->next) {
		if (node_is(n, "element")) {
			parse_element_node(n);
		} else if (node_is(n, "group")) {
			const char *gname = node_attrib_ci(n, "name");
			if (!gname || !gname[0])
				continue;
			LayGroup grp;
			grp.name = gname;
			grp.has_explicit_bounds = false;
			grp.has_bounds = false;
			grp.node = n;
			const struct rxml_node *bnode = find_bounds_child(n);
			if (bnode) {
				grp.has_explicit_bounds = true;
				if (parse_bounds_node(bnode, &grp.bounds))
					grp.has_bounds = true;
			}
			groups.push_back(grp);
		}
	}

	// Resolve intrinsic child-union bounding boxes for groups without explicit <bounds>.
	std::vector<LayRect> computed_bounds(groups.size());
	std::vector<bool> computed_ok(groups.size(), false);
	for (size_t i = 0; i < groups.size(); i++) {
		if (!groups[i].has_explicit_bounds) {
			std::vector<bool> visiting(groups.size(), false);
			visiting[i] = true;
			computed_ok[i] = compute_group_union_rec(
				groups[i].node, groups, &visiting, &computed_bounds[i], 0);
		}
	}
	for (size_t i = 0; i < groups.size(); i++) {
		if (!groups[i].has_explicit_bounds && computed_ok[i]) {
			groups[i].bounds = computed_bounds[i];
			groups[i].has_bounds = true;
		}
	}

	unsigned view_num = 0;
	for (const struct rxml_node *n = root->children; n; n = n->next) {
		if (node_is(n, "view")) {
			parse_view_node(n, groups, max_slots, view_num);
			view_num++;
		}
	}

	if (s_views.empty()) {
		retro_artwork_reset();
		return;
	}

	assign_stable_slots(max_slots);
	s_auto_view_idx = select_auto_view_index();
	s_view_activated = false;
	s_active_view_idx = -1;
}

void retro_artwork_push_options(std::vector<const retro_core_option_v2_definition*> &vars_systems)
{
	vars_systems.push_back(&s_artwork_opt_def);

	if (s_views.empty())
		return;

	memset(&s_view_opt_def, 0, sizeof(s_view_opt_def));
	s_view_opt_values.clear();
	s_view_opt_values.push_back("auto");

	size_t n = std::min(s_views.size(), (size_t)kMaxViewOptions);
	for (size_t i = 0; i < n; i++)
		s_view_opt_values.push_back(s_views[i].name);

	s_view_opt_def.key = "fbneo-artwork-view";
	s_view_opt_def.desc = "Cabinet Artwork View";
	s_view_opt_def.info = "Select which MAME .lay view to display";
	s_view_opt_def.category_key = "video";
	for (size_t i = 0; i < s_view_opt_values.size(); i++) {
		s_view_opt_def.values[i].value = s_view_opt_values[i].c_str();
		s_view_opt_def.values[i].label = (i == 0) ? "Auto" : NULL;
	}
	s_view_opt_def.values[s_view_opt_values.size()].value = NULL;
	s_view_opt_def.values[s_view_opt_values.size()].label = NULL;
	s_view_opt_def.default_value = s_view_opt_def.values[0].value;

	vars_systems.push_back(&s_view_opt_def);
}

void retro_artwork_apply_variables(retro_environment_t env_cb)
{
	bool want_enabled = true;
	if (env_cb) {
		struct retro_variable var = { 0, 0 };
		var.key = "fbneo-artwork";
		if (env_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
			if (strcmp(var.value, "disabled") == 0)
				want_enabled = false;
			else if (strcmp(var.value, "enabled") == 0)
				want_enabled = true;
		}
	}

	if (!want_enabled) {
		s_enabled = false;
		s_view_activated = true;
		s_active_view_idx = -1;
		deactivate_all_slots();
		return;
	}

	s_enabled = true;
	if (s_views.empty()) {
		s_view_activated = true;
		s_active_view_idx = -1;
		return;
	}

	int target_idx = s_auto_view_idx;
	if (env_cb) {
		struct retro_variable var = { 0, 0 };
		var.key = "fbneo-artwork-view";
		if (env_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value && var.value[0] != '\0') {
			if (strcmp(var.value, "auto") != 0) {
				for (size_t i = 0; i < s_views.size(); i++) {
					if (s_views[i].name == var.value) {
						target_idx = (int)i;
						break;
					}
				}
			}
		}
	}

	if (!s_view_activated || target_idx != s_active_view_idx)
		activate_view(target_idx);
}

bool retro_artwork_is_enabled(void)
{
	return s_enabled;
}

unsigned retro_artwork_slot_count(void)
{
	return (unsigned)s_slots.size();
}

const RetroArtworkLayer *retro_artwork_get_slot(unsigned slot)
{
	if (slot >= s_slots.size())
		return NULL;
	ensure_activated();
	return &s_slots[slot].layer;
}

bool retro_artwork_active_view_has_overlay(void)
{
	if (!s_enabled || s_views.empty() || s_slots.empty())
		return false;
	ensure_activated();
	for (size_t i = 0; i < s_slots.size(); i++) {
		const RetroArtworkLayer &l = s_slots[i].layer;
		if (l.active && l.pixels != NULL &&
		    l.blend == RETRO_VIDEO_SCREEN_BLEND_MULTIPLY &&
		    l.x < 1.0f && (l.x + l.width) > 0.0f &&
		    l.y < 1.0f && (l.y + l.height) > 0.0f)
			return true;
	}
	return false;
}
