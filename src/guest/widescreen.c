/*
 * Widescreen for Star Wars Jedi Starfighter: 16:9 and 21:9, ours.
 *
 * The game has no widescreen mode (its only aspect logic is the cutscene
 * letterbox) and renders a 640x480 4:3 frame. With the Aspect setting at
 * 16:9 or 21:9 the picture is drawn anamorphic, as Orta Recomp shows its
 * game's own 16:9 mode: the frame keeps its size, every perspective draw
 * sees a wider field of view, and the window pass shows the frame at the
 * wide shape (renderer.c, present_to_window). In d3d_hle.c: the
 * projection's x scale (fixed function) or the viewport scale in c[58]
 * (vertex programs) times jsf_widescreen_k(); screen-space draws (the HUD,
 * the game's own 2D) squeezed back by the same factor about the middle, or
 * with HUD Edges out toward the sides (hud_squeeze); anything as wide as
 * the screen (backgrounds, fades, the letterbox, movies) stretched.
 *
 * The game culls to its view frustum (0x000169BF), built from its camera:
 * that is widened too (below), or the sun's glow and whatever else it
 * tests went out near the wide screen's sides while still in view. The
 * camera itself (its projection, 0x0001F8BD; world to screen, 0x000271ED)
 * stays 4:3, so the 2D the game places with it lines up with the squeezed
 * HUD.
 *
 * The setting switches at the next frame.
 */

#include "recomp_types.h"
#include "config.h"

#include <SDL3/SDL.h>

#include <math.h>
#include <stdio.h>
#include <string.h>

/* A static menu screen (d3d_hle.c: a menu's backdrop and little 3D)
 * is drawn and shown as the 4:3 the game made it: the Flash menus fill
 * their shapes with bitmaps whose coordinates come from the positions,
 * so a squeezed shape cut its picture off instead of narrowing it. */
static bool menu_43;

void jsf_widescreen_set_menu(bool on)
{
    menu_43 = on;
}

bool jsf_widescreen_active(void)
{
    return jsf_settings_get()->aspect != JSF_ASPECT_4_3 && !menu_43;
}

float jsf_widescreen_ratio(void)
{
    if (menu_43)
        return 4.0f / 3.0f;
    switch (jsf_settings_get()->aspect) {
    case JSF_ASPECT_16_9: return 16.0f / 9.0f;
    case JSF_ASPECT_21_9: return 64.0f / 27.0f;
    default:              return 4.0f / 3.0f;
    }
}

/* How much narrower a 4:3 picture's x becomes in the wide frame: the 3D
 * views' x scale and the 2D draws' squeeze. 1 at 4:3. */
float jsf_widescreen_k(void)
{
    return (4.0f / 3.0f) / jsf_widescreen_ratio();
}

bool jsf_widescreen_needs_restart(void) { return false; }
/* The directions (from the middle, the 4:3 picture's pixels, x squeezed as
 * the wide picture is) of the targets given an off-screen arrow, this frame
 * and the last (sub_00121A12 below). */
#define MAX_ARROWS 32
static float arrows[2][MAX_ARROWS][2];
static int narrows[2], arrow_fill;

/* The targets the game marks on the screen, where and how big (their
 * brackets' radius), this frame and the last, in the 4:3 picture's pixels
 * as the game draws their markers. */
#define MAX_MARKED 32
static float marked[2][MAX_MARKED][3];
static int nmarked[2];

/* The sprites of the targets' markers (the marker's +0x78 to +0x98: the
 * bracket +0x84, the off-screen arrow +0x80, the arcs and lead triangle),
 * as the marker routine had them in the last few frames. A HUD draw with
 * one of them on the guest stack is that marker's (the game drawing the
 * sprite): not a panel's, whatever it is over. */
#define MARKER_SLOTS 1024u
static struct { uint32_t p; uint64_t frame; } msprites[MARKER_SLOTS];
static uint64_t ws_frame = 1;
static uint32_t sprites_new;   /* sprites seen for the first time: a 'no' kept is stale */

static void marker_sprite_add(uint32_t p)
{
    uint32_t h = (p * 2654435761u >> 8) & (MARKER_SLOTS - 1);

    for (uint32_t i = 0; i < 32; i++) {
        uint32_t k = (h + i) & (MARKER_SLOTS - 1);
        if (msprites[k].p == p || !msprites[k].p || msprites[k].frame + 120 < ws_frame) {
            if (msprites[k].p != p)
                sprites_new++;
            msprites[k].p = p;
            msprites[k].frame = ws_frame;
            return;
        }
    }
}

static bool marker_sprite_is(uint32_t p)
{
    uint32_t h = (p * 2654435761u >> 8) & (MARKER_SLOTS - 1);

    for (uint32_t i = 0; i < 32; i++) {
        uint32_t k = (h + i) & (MARKER_SLOTS - 1);
        if (msprites[k].p == p)
            return msprites[k].frame + 3 >= ws_frame;
        if (!msprites[k].p)
            return false;
    }
    return false;
}

/* The object the game is drawing (0x000259AD, its argument: every HUD
 * sprite is drawn through it), for the HUD draws it makes. */
static uint32_t drawn_obj;

void sub_000259AD_enter(void)
{
    drawn_obj = MEM32(g_esp + 4);
}

unsigned jsf_widescreen_drawn_object(void)
{
    return drawn_obj;
}

/* How the last draw was found to be a marker's (for the capture's log). */
static char marker_how[64];

const char *jsf_widescreen_marker_how(void)
{
    return marker_how;
}

static bool ptr_ok(uint32_t v)
{
    return v >= 0x00010000u && v < 0x08000000u && !(v & 3u);
}

/* A marker's sprite: the object being drawn is one, or points to one (or
 * to a marker) in its first 0x200 bytes, or one of the objects it points
 * to in its first 0x100 does in its own first 0x40 (a bracket's pieces
 * share a group at +0x68), or a sprite points to the drawn object in its
 * first 0x200 bytes; else one on the guest stack. The answer for an
 * object is kept 30 frames (the HUD's objects last). */
static uint32_t find_sprite(uint32_t o)
{
    if (marker_sprite_is(o)) {
        snprintf(marker_how, sizeof marker_how, "is one");
        return o;
    }
    for (uint32_t f = 0; f < 0x200u; f += 4) {
        uint32_t v = MEM32(o + f);
        if (ptr_ok(v) && marker_sprite_is(v)) {
            snprintf(marker_how, sizeof marker_how, "object+%x -> it", f);
            return v;
        }
    }
    for (uint32_t f = 0; f < 0x100u; f += 4) {
        uint32_t v = MEM32(o + f);
        if (!ptr_ok(v) || v == o)
            continue;
        for (uint32_t g = 0; g < 0x40u; g += 4) {
            uint32_t w = MEM32(v + g);
            if (ptr_ok(w) && marker_sprite_is(w)) {
                snprintf(marker_how, sizeof marker_how, "object+%x -> %08x+%x -> it", f, v, g);
                return w;
            }
        }
    }
    for (uint32_t k = 0; k < MARKER_SLOTS; k++) {
        uint32_t c = msprites[k].p;
        if (!c || msprites[k].frame + 3 < ws_frame)
            continue;
        for (uint32_t f = 0; f < 0x200u; f += 4)
            if (MEM32(c + f) == o) {
                snprintf(marker_how, sizeof marker_how, "it+%x -> object", f);
                return c;
            }
    }
    return 0;
}

#define VERDICT_SLOTS 1024u
static struct { uint32_t o, sprite, gen; uint64_t frame; char how[64]; } verdicts[VERDICT_SLOTS];

unsigned jsf_widescreen_marker_sprite(unsigned esp)
{
    uint32_t o = drawn_obj;

    marker_how[0] = 0;
    if (ptr_ok(o)) {
        uint32_t k = (o * 2654435761u >> 8) & (VERDICT_SLOTS - 1);
        if (verdicts[k].o == o && verdicts[k].frame + 30 > ws_frame &&
            (verdicts[k].sprite || verdicts[k].gen == sprites_new)) {
            memcpy(marker_how, verdicts[k].how, sizeof marker_how);
            if (verdicts[k].sprite && !marker_sprite_is(verdicts[k].sprite))
                verdicts[k].frame = 0;          /* its marker is gone: look again */
            else
                return verdicts[k].sprite;
        }
        verdicts[k].o = o;
        verdicts[k].frame = ws_frame;
        verdicts[k].gen = sprites_new;
        verdicts[k].sprite = find_sprite(o);
        memcpy(verdicts[k].how, marker_how, sizeof marker_how);
        if (verdicts[k].sprite)
            return verdicts[k].sprite;
    }
    for (uint32_t a = esp; a < esp + 0x800u; a += 4) {
        uint32_t v = MEM32(a);
        if (ptr_ok(v) && marker_sprite_is(v)) {
            snprintf(marker_how, sizeof marker_how, "on the stack");
            return v;
        }
    }
    return 0;
}

void jsf_widescreen_frame(void)
{
    ws_frame++;
    drawn_obj = 0;
    arrow_fill ^= 1;
    narrows[arrow_fill] = 0;
    nmarked[arrow_fill] = 0;
}

/* Around a target: its bracket, and the arcs and lead triangle beside it
 * (a target's yellow arc, drawn after the panels, sat on the right
 * panel's top edge and went to the side with it). */
bool jsf_widescreen_marker_at(float x, float y)
{
    for (int f = 0; f < 2; f++)
        for (int i = 0; i < nmarked[f]; i++) {
            float dx = x - marked[f][i][0], dy = y - marked[f][i][1], r = 1.5f * marked[f][i][2] + 24.0f;
            if (dx * dx + dy * dy <= r * r)
                return true;
        }
    return false;
}

static void arrow_add(float dx, float dy)
{
    if (narrows[arrow_fill] < MAX_ARROWS) {
        arrows[arrow_fill][narrows[arrow_fill]][0] = dx;
        arrows[arrow_fill][narrows[arrow_fill]][1] = dy;
        narrows[arrow_fill]++;
    }
}

/* The game puts the arrow on the 4:3 picture's border along the way from
 * the middle toward the target (atan2 at 0x00122474, then the border by
 * the corners' angle): a piece within 10 degrees of that way, a third of
 * the way out or more. */
bool jsf_widescreen_arrow_at(float x, float y, int w, int h)
{
    float vx = x - 0.5f * (float)w, vy = y - 0.5f * (float)h, v = sqrtf(vx * vx + vy * vy);

    if (v < (float)h / 6.0f)
        return false;
    for (int f = 0; f < 2; f++)
        for (int i = 0; i < narrows[f]; i++) {
            float dx = arrows[f][i][0], dy = arrows[f][i][1], d = sqrtf(dx * dx + dy * dy);
            if (d > 0.0f && (vx * dx + vy * dy) >= 0.985f * v * d)
                return true;
        }
    return false;
}

/* The view frustum from a perspective camera (thiscall, the frustum in
 * ecx; the camera, argument 0; `ret 4`; called from 0x0001A5C8). It takes
 * sin and cos of half the camera's horizontal field of view (+0x90,
 * radians) for the side planes and its height over width (+0x94, 0.75)
 * for the top and bottom. For widescreen the camera is lent a field of
 * view as much wider as the screen is, with the height over width
 * narrowed to match so the vertical view is the same, and given back
 * after: the culling then covers what the wide picture shows. */
/* View frustums built since the last Swap: the game renders a 3D view
 * (none on a loading screen or a menu of its own). */
static unsigned frustums;

unsigned jsf_widescreen_take_frustums(void)
{
    unsigned n = frustums;
    frustums = 0;
    return n;
}

extern void sub_000169BF_gen(void);
void sub_000169BF(void)
{
    uint32_t cam = MEM32(g_esp + 4);
    float k = jsf_widescreen_k(), fov, aspect;

    frustums++;
    if (k >= 1.0f || !cam) {
        sub_000169BF_gen();
        return;
    }
    fov = MEMF(cam + 0x90);
    aspect = MEMF(cam + 0x94);
    if (!(fov > 0.0f && fov < 3.1f)) {
        sub_000169BF_gen();
        return;
    }
    MEMF(cam + 0x90) = 2.0f * atanf(tanf(0.5f * fov) / k);
    MEMF(cam + 0x94) = aspect * k;
    sub_000169BF_gen();
    MEMF(cam + 0x90) = fov;
    MEMF(cam + 0x94) = aspect;
}

/* A target's marker (0x0012204E, thiscall on the marker; the camera in
 * edi): after drawing the bracket it tests whether the target, its screen
 * position (0x000271ED, the 4:3 picture's pixels) plus and minus the
 * bracket's radius, is inside 0..width and 0..height (inline, from
 * 0x00122395), then whether the point is (0x0002726F); if either says no,
 * or the target is behind the camera, the off-screen arrow is drawn,
 * placed from the middle toward that position. Wide, a target out past the
 * 4:3 picture's side is still on the screen, and got an arrow at the 4:3
 * border as well as its bracket.
 *
 * Just before the tests it calls 0x00121A12 with 0 (thiscall, `ret 4`;
 * with 1 at 0x0012221E for a target behind the camera, then the arrow);
 * here its x there ([ebp+0x38], ebp the caller's: the frame is esp + 0x84
 * at both calls) is squeezed toward the middle as the wide picture is, so
 * the tests and the arrow see where the target is on the wide screen in
 * the 4:3 picture's pixels, as the HUD is drawn. The bracket is drawn
 * already; nothing after the tests reads the x. The direction of each
 * target given an arrow is kept for the HUD (jsf_widescreen_arrow_at). */
extern void sub_00121A12_gen(void);
void sub_00121A12(void)
{
    float k = jsf_widescreen_k();
    uint32_t ret = MEM32(g_esp), arg = MEM32(g_esp + 4);

    if ((ret == 0x00122395u && arg == 0u) || (ret == 0x00122227u && arg == 1u))
    {
        static int logged;
        if (g_ecx)
            marker_sprite_add(g_ecx);   /* the marker itself */
        for (uint32_t o = 0x78u; o <= 0x98u; o += 4) {
            uint32_t sp = g_ecx ? MEM32(g_ecx + o) : 0;
            if (sp >= 0x00010000u && sp < 0x08000000u && !(sp & 3u)) {
                uint32_t root = MEM32(sp + 0x90u);
                marker_sprite_add(sp);
                /* what it draws: an arc's piece is the object at +0x90
                 * (owner's capture: 'it+90 -> object'); the bracket's eight
                 * pieces, maybe its parts, pointing back to it */
                if (root >= 0x00010000u && root < 0x08000000u && !(root & 3u))
                    marker_sprite_add(root);
            }
        }
        if (logged++ < 4 && g_ecx)
            SDL_Log("widescreen: marker %08x, its sprites +78.. %08x %08x %08x %08x %08x %08x %08x %08x %08x", g_ecx,
                    MEM32(g_ecx + 0x78), MEM32(g_ecx + 0x7C), MEM32(g_ecx + 0x80), MEM32(g_ecx + 0x84),
                    MEM32(g_ecx + 0x88), MEM32(g_ecx + 0x8C), MEM32(g_ecx + 0x90), MEM32(g_ecx + 0x94),
                    MEM32(g_ecx + 0x98));
    }
    if (k < 1.0f && ((ret == 0x00122395u && arg == 0u) || (ret == 0x00122227u && arg == 1u))) {
        uint32_t ebp = g_esp + 0x84u, cam = g_edi, mk = MEM32(g_ecx + 0x84u);
        uint32_t back = MEM32(ebp + 0x74u);     /* 0x0012204E's own return */
        int w = (int)MEM32(cam + 8), h = (int)MEM32(cam + 12);
        float x = MEMF(ebp + 0x38u), y = MEMF(ebp + 0x3cu);
        if (back >= 0x00010000u && back < 0x00210000u && w >= 320 && w <= 4096 && h >= 240 && h <= 4096 &&
            isfinite(x) && isfinite(y) && fabsf(x) < 1.0e6f && fabsf(y) < 1.0e6f) {
            static int logged;
            float xs = 0.5f * (float)w + (x - 0.5f * (float)w) * k;
            /* the bracket's radius, as the test takes it (0x0012239B) */
            float r = mk ? MEMF(mk + 0x28u) * MEMF(0x0028CBD8u) : 0.0f;
            MEMF(ebp + 0x38u) = xs;
            if (!isfinite(r))
                r = 0.0f;
            if (arg == 0u && nmarked[arrow_fill] < MAX_MARKED) {   /* in front: its marker drawn at x, y */
                marked[arrow_fill][nmarked[arrow_fill]][0] = x;
                marked[arrow_fill][nmarked[arrow_fill]][1] = y;
                marked[arrow_fill][nmarked[arrow_fill]][2] = r < 120.0f ? r : 120.0f;
                nmarked[arrow_fill]++;
            }
            if (arg == 1u || xs - r < 0.0f || xs + r > (float)w || y - r < 0.0f || y + r > (float)h)
                arrow_add(xs - 0.5f * (float)w, y - 0.5f * (float)h);
            if (logged++ < 3)
                SDL_Log("widescreen: target marker test%s, x %.1f -> %.1f (y %.1f, radius %.1f, screen %d x %d, "
                        "from %08x)", arg ? " (behind)" : "", x, xs, y, r, w, h, back);
        }
    }
    sub_00121A12_gen();
}
