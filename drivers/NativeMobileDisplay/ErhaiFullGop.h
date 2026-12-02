#pragma once
#include <pexpert/pexpert.h>

/* The early panic console is intentionally limited to 600 rows. Once the
 * display driver maps the reserved panel aperture, it can use all 2400. */
static inline int erhai_full_gop(PE_Video *video)
{
	const int status = PE_current_console(video);
	if (!status && video->v_baseAddr == 0xfc800000 && video->v_width == 3392 &&
	    video->v_height == 600 && video->v_rowBytes == 13568 && video->v_depth == 32 && !video->v_rotate) {
		video->v_height = 2400;
	}
	return status;
}

#define PE_current_console(video) erhai_full_gop(video)
