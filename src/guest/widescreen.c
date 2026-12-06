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

/* Nodes the game moves (0x0002EB47, the scene node's SetPosition:
 * thiscall, the node in ecx, a pointer to x, y, z; stored at node+0x78):
 * where each was put, and the last frame it moved. The in-flight HUD is
 * 3D through an orthographic projection onto the screen's pixels, a
 * model's world translation its pixel position: a HUD piece at a place a
 * node moved to in the last few frames is a marker's -- placed by the
 * camera on what it marks, every frame -- and the panels' pieces, laid
 * out once, never are, whatever comes and goes on them. */
#define NODE_SLOTS 8192u
static struct { uint32_t node; float x, y, z; uint64_t moved; uint32_t moves; } nodes[NODE_SLOTS];
/* the places nodes moved to lately: checked against each HUD draw */
#define MAX_MOVES 4096
static struct { float x, y, z; uint64_t frame; } moves[MAX_MOVES];
static int nmoves;

void sub_0002EB47_enter(void)
{
    uint32_t node = g_ecx, v = MEM32(g_esp + 4), h;
    float x, y, z;

    if (!node || v < 0x00010000u || v >= 0x08000000u)
        return;
    x = MEMF(v);
    y = MEMF(v + 4);
    z = MEMF(v + 8);
    if (!isfinite(x) || !isfinite(y) || !isfinite(z))
        return;
    h = (node * 2654435761u >> 8) & (NODE_SLOTS - 1);
    for (uint32_t i = 0; i < 16; i++) {
        uint32_t k = (h + i) & (NODE_SLOTS - 1);
        if (nodes[k].node == node) {
            if (nodes[k].x != x || nodes[k].y != y || nodes[k].z != z) {
                /* moving: twice in ten frames (a piece put once where it
                 * shows, a panel's, is not) */
                nodes[k].moves = nodes[k].moved + 10 >= ws_frame ? nodes[k].moves + 1 : 1;
                nodes[k].moved = ws_frame;
                nodes[k].x = x;
                nodes[k].y = y;
                nodes[k].z = z;
                if (nodes[k].moves >= 2 && nmoves < MAX_MOVES) {
                    moves[nmoves].x = x;
                    moves[nmoves].y = y;
                    moves[nmoves].z = z;
                    moves[nmoves].frame = ws_frame;
                    nmoves++;
                }
            }
            return;
        }
        if (!nodes[k].node || nodes[k].moved + 600 < ws_frame) {
            nodes[k].node = node;
            nodes[k].x = x;
            nodes[k].y = y;
            nodes[k].z = z;
            nodes[k].moved = 0;
            nodes[k].moves = 0;
            return;
        }
    }
}

/* Whether a HUD piece drawn at world (x, y) -- its pixel position -- is a
 * target marker's: the place of one of the markers' widgets now
 * (marker_sprite_add, their +0x78), or a place a moving node went to in
 * the last three frames. Within a hundredth of a pixel. */
/* A node's place (x, y, z: +0x78) against a draw's world translation
 * (wx, wy, wz): the world's x and z are the screen's x and y, the node's
 * x and y; the world's y is a layer, the node's z through its parents
 * (owner's capture: the green bracket's widget at 646.02, 369.01, 2200,
 * its pieces drawn at 646.02, 4207.87, 369.01). Checked on five captures:
 * every marker piece (brackets, arcs, the lead triangle) matches, no
 * panel piece does. */
static bool same_place(float x, float y, float z, float wx, float wy, float wz)
{
    (void)z;
    (void)wy;
    return SDL_fabsf(x - wx) < 0.01f && SDL_fabsf(y - wz) < 0.01f;
}

/* For the capture's log: the marker widgets and recent moves at the same
 * x, and how they compare. */
void jsf_widescreen_marker_nearest(float wx, float wy, float wz, char *out, int len)
{
    int n = 0, shown = 0;

    out[0] = 0;
    for (uint32_t k = 0; k < MARKER_SLOTS && shown < 2; k++) {
        uint32_t c = msprites[k].p;
        if (!c || msprites[k].frame + 3 < ws_frame || SDL_fabsf(MEMF(c + 0x78) - wx) >= 0.01f)
            continue;
        n += snprintf(out + n, (size_t)(len - n > 0 ? len - n : 0), "widget %.2f,%.2f,%.2f; ", MEMF(c + 0x78),
                      MEMF(c + 0x7C), MEMF(c + 0x80));
        shown++;
    }
    for (int i = 0; i < nmoves && shown < 4; i++)
        if (moves[i].frame + 3 >= ws_frame && SDL_fabsf(moves[i].x - wx) < 0.01f) {
            n += snprintf(out + n, (size_t)(len - n > 0 ? len - n : 0), "move %.2f,%.2f,%.2f; ", moves[i].x, moves[i].y,
                          moves[i].z);
            shown++;
        }
    if (!shown)
        n = snprintf(out, (size_t)len, "nothing at that x (%d moves)", nmoves);
    {
        float ax;
        if (n < len && jsf_widescreen_arrow_place(wx, wy, wz, &ax))
            snprintf(out + n, (size_t)(len - n), " arrow's at %.2f", ax);
    }
}

/* Whether a HUD piece drawn at world (x, y, z) is a target marker's: the
 * place of one of the markers' widgets now (marker_sprite_add, their
 * +0x78), or a place a moving node went to in the last three frames. */
/* The markers' off-screen arrows (each marker's +0x80 widget, placed on
 * the 4:3 border by 0x00122445 on), the last few frames: a marker piece
 * at one's place is the arrow's. Told by the direction to its target,
 * pieces near the edge of the 10 degrees allowed went from the border to
 * the middle and back (owner's report: the arrows jumped about). */
#define MAX_ARROW_NODES 64
static struct { uint32_t node; uint64_t frame; } arrow_nodes[MAX_ARROW_NODES];

static void arrow_node_add(uint32_t node)
{
    int free_i = -1;

    for (int i = 0; i < MAX_ARROW_NODES; i++) {
        if (arrow_nodes[i].node == node) {
            arrow_nodes[i].frame = ws_frame;
            return;
        }
        if (free_i < 0 && (!arrow_nodes[i].node || arrow_nodes[i].frame + 120 < ws_frame))
            free_i = i;
    }
    if (free_i >= 0) {
        arrow_nodes[free_i].node = node;
        arrow_nodes[free_i].frame = ws_frame;
    }
}

/* A marker piece drawn at world (x, y, z) within 60 of the 4:3 picture's
 * pixels of an arrow being shown (the arrow, and the arcs and triangle
 * drawn with it at the border), on the arrow's layer: the arrow's x in
 * *ax. The layer (y, the node's +0x80) keeps the bracket and the shield
 * marker out: they sit at 4000 and up, the arrow and its arcs about 2100
 * to 2200, and a bracket half off the screen has the arrow at its own
 * place (owner's report: a defended target's marker jumped to the edge). */
bool jsf_widescreen_arrow_place(float x, float y, float z, float *ax)
{
    for (int i = 0; i < MAX_ARROW_NODES; i++) {
        uint32_t c = arrow_nodes[i].node;
        float dx, dy;
        if (!c || arrow_nodes[i].frame + 3 < ws_frame)
            continue;
        dx = MEMF(c + 0x78) - x;
        dy = MEMF(c + 0x7C) - z;
        if (dx * dx + dy * dy <= 60.0f * 60.0f && fabsf(MEMF(c + 0x80) - y) <= 300.0f) {
            *ax = MEMF(c + 0x78);
            return true;
        }
    }
    return false;
}

bool jsf_widescreen_marker_place(float x, float y, float z)
{
    for (uint32_t k = 0; k < MARKER_SLOTS; k++) {
        uint32_t c = msprites[k].p;
        if (!c || msprites[k].frame + 3 < ws_frame)
            continue;
        if (same_place(MEMF(c + 0x78), MEMF(c + 0x7C), MEMF(c + 0x80), x, y, z))
            return true;
    }
    for (int i = 0; i < nmoves; i++)
        if (moves[i].frame + 3 >= ws_frame && same_place(moves[i].x, moves[i].y, moves[i].z, x, y, z))
            return true;
    return false;
}

void jsf_widescreen_frame(void)
{
    int n = 0;

    ws_frame++;
    for (int i = 0; i < nmoves; i++)     /* the last three frames' */
        if (moves[i].frame + 3 >= ws_frame)
            moves[n++] = moves[i];
    nmoves = n;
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
            if (sp >= 0x00010000u && sp < 0x08000000u && !(sp & 3u))
                marker_sprite_add(sp);      /* a widget: a scene node, its place at +0x78 */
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
            if (arg == 1u || xs - r < 0.0f || xs + r > (float)w || y - r < 0.0f || y + r > (float)h) {
                uint32_t an = MEM32(g_ecx + 0x80u);     /* the arrow widget, shown */
                arrow_add(xs - 0.5f * (float)w, y - 0.5f * (float)h);
                if (an >= 0x00010000u && an < 0x08000000u && !(an & 3u))
                    arrow_node_add(an);
            }
            if (logged++ < 3)
                SDL_Log("widescreen: target marker test%s, x %.1f -> %.1f (y %.1f, radius %.1f, screen %d x %d, "
                        "from %08x)", arg ? " (behind)" : "", x, xs, y, r, w, h, back);
        }
    }
    sub_00121A12_gen();
}
