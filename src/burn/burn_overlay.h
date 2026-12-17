#ifndef _BURN_OVERLAY_H
#define _BURN_OVERLAY_H

#include <stddef.h>
#include "burnint.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef INT32 (*BurnOverlayIsEnabledFn)(void);
typedef void (*BurnOverlayFillXRGB8888Fn)(UINT32 *dst, size_t pitch_bytes);

typedef struct BurnOverlayInfo {
	INT32 width;
	INT32 height;
	BurnOverlayIsEnabledFn is_enabled;
	BurnOverlayFillXRGB8888Fn fill_xrgb8888;
} BurnOverlayInfo;

extern INT32 bBurnExternalOverlay;

void BurnOverlayRegister(const BurnOverlayInfo *info);
void BurnOverlayClear(void);
const BurnOverlayInfo *BurnOverlayGet(void);

#ifdef __cplusplus
}
#endif

#endif
