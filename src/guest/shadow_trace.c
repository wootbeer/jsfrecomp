/*
 * JSF_SHADOW_TRACE=n: a line a frame for n frames, from the first with
 * anything in it, describing the shadow casters' list.
 *
 * The shadow pass (0x00025F85, thiscall on the shadow manager) draws the
 * first two of its list (+0x6DC..+0x6E0, pointers to records) into the
 * shadow map's two 1024x1024 halves; a surface is compared with the map
 * only when its object was drawn there this frame (the record's +0x24,
 * set at 0x00026386), else it is lit. Records are added at 0x00024087,
 * with +0x28 the object, +0x0C..+0x14 its position, +0x18 its radius and
 * +0x20 its size on the screen (an int: radius over distance, through
 * the camera's field of view; under 32 not added), and the list is sorted
 * by that, biggest first. Buildings flicker between shadowed and lit: this
 * shows whether the list or its order changes from frame to frame.
 */

#include "recomp_types.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>

void sub_00025F85_enter(void)
{
    static long left = -1;
    uint32_t mgr = g_ecx, first, last, n;
    char line[1024];
    int len;

    if (left < 0) {
        const char *e = SDL_getenv("JSF_SHADOW_TRACE");
        left = e ? atol(e) : 0;
        if (left > 0)
            SDL_Log("shadow trace: %ld frames (JSF_SHADOW_TRACE)", left);
    }
    if (left == 0 || !mgr)
        return;
    first = MEM32(mgr + 0x6DC);
    last = MEM32(mgr + 0x6E0);
    if (first == last || last < first || last - first > 4 * 64)
        return;
    left--;
    n = (last - first) / 4;
    len = snprintf(line, sizeof line, "shadow trace: %u casters:", n);
    for (uint32_t i = 0; i < n && i < 8 && len < (int)sizeof line - 96; i++) {
        uint32_t r = MEM32(first + 4 * i);
        if (!r)
            continue;
        len += snprintf(line + len, sizeof line - (size_t)len, " [%08x size %d r %.1f at %.0f,%.0f,%.0f drawn %u]",
                        MEM32(r + 0x28), (int)MEM32(r + 0x20), MEMF(r + 0x18), MEMF(r + 0x0C), MEMF(r + 0x10),
                        MEMF(r + 0x14), MEM8(r + 0x24));
    }
    SDL_Log("%s", line);
}
