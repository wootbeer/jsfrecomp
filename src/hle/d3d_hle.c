/*
 * Direct3D, replaced at its API (in progress).
 *
 * Like DirectSound, the title links the XDK's Direct3D library, which drives
 * the NV2A GPU directly. Its entry points are replaced here one by one.
 *
 * First written for JSRF (XDK 4134), then Orta Recomp's (XDK 4928; its
 * original is src/hle/orta/d3d_hle.c). Addresses are Jedi Starfighter's (XDK
 * 4361), mapped by XbSymbolDatabase name, each checked in this game's own
 * code: the same `ret N` as Orta's and the same shape. Where 4361 differs
 * from 4928 it says so. Not found in this XBE (not linked, or not matched):
 * CopyRects, DrawIndexedVerticesUP, SetGammaRamp, Begin/SetVertexData/End;
 * their hooks are kept under #if 0 for when they turn up.
 *
 * Same conventions as dsound_hle.c: __stdcall, arguments at g_esp + 4 + 4n,
 * each function pops exactly what the original's `ret N` did.
 */

#include "recomp_types.h"

#include "config.h"
#include "gfx/renderer.h"
#include "gfx/vsh_spec.h"
#include "gfx/xtex.h"
#include "guest/guest.h"
#include "guest/vsh.h"
#include "xbox_memory_layout.h"

#include <SDL3/SDL.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#define HAVE_SSE2 1
#endif

/* D3D__pDevice. The device is a static struct at 0x00234C60 (Direct3D_
 * CreateDevice points this at it); its first word is the push-buffer cursor. */
#define D3D_DEVICE_PTR      0x00237740u
/* D3DDevice::m_VBlankCallback (XbSymbolDatabase; Orta's 4928 had 0x2550,
 * JSRF's 4134 0x242C). */
#define DEV_VBLANK_CALLBACK 0x2430u
/* The surfaces GetBackBuffer returns: index 0 at +0x207C, -1 (the front
 * buffer) at +0x2080 (GetBackBuffer, 0x002270E0). */
#define DEV_BACKBUFFERS     0x207Cu
#define DEV_ENABLED_LIGHTS  0x0398u         /* LightEnable's list of lights, linked at +0x8C (as 4928) */

/* NTSC: 60000/1001 Hz. */
#define VBLANK_NS 16683333ull

extern recomp_func_t recomp_lookup(uint32_t xbox_va);

static Uint64 epoch;              /* time of vblank 0 */
static SDL_AtomicInt last_called;  /* last vblank whose callback has run */
static uint32_t vblank_data;       /* guest D3DVBLANKDATA */
static int swap_interval = 1;      /* vblanks per Swap; 0 = immediate */

static void note_backbuffers(void);

/* Draw calls since the last fps line: made, drawn, and dropped (no vertex
 * data, an unhandled FVF or a program never created). */
/* Only guest code touches these (draws and Swap), and the guest CPU lock
 * runs it one thread at a time: plain counters. */
static uint32_t draws_called, draws_drawn, draws_dropped;

/* The HUD's 2D pieces drawn this frame (orthographic, smaller than the
 * screen): their bounds in the game's pixels and where they were squeezed
 * toward. A perspective draw whose origin lands inside one -- the target
 * display's ship, posed by its world matrix to sit in its ring -- is a 3D
 * piece of the HUD and goes where that piece went. Cleared at Swap. */
/* 3D draws on the screen (perspective or programs, depth-tested) this
 * frame and the last: a menu with a 3D scene behind it (the title over the
 * attract demo) stays widescreen; one without is shown at 4:3. */
static uint32_t scene_draws, scene_draws_last;
/* Screen-space draws on the screen (pretransformed or orthographic: the
 * Flash menus' pieces, the briefing, the HUD), this frame and the last. */
static uint32_t flat_draws, flat_draws_last;
/* The part of the screen those cover, visible ones only, on a grid of
 * 32 x 24 cells (a cell counts once however many pieces overlap it: the
 * HUD's rings are many layered quads): the briefing's panel most of it,
 * the flight HUD a fifth or so. */
#define COVER_W 32
#define COVER_H 24
static uint32_t cover_cells[COVER_H];
static float flat_area_last;
/* A screen over play (the pause menu, the briefing between missions:
 * its 2D over half the screen, the level's 3D behind): the 3D stays wide
 * and every 2D piece, full-width ones too, is squeezed toward the middle
 * alike, so the panel keeps its shape and nothing snaps to 4:3. */
static bool overlay_screen;

#define MAX_HUD_BOXES 64
static struct { float b[4], anchor; } hud_boxes[MAX_HUD_BOXES];
static int nhud_boxes;
/* The HUD pieces play put against a side (HUD Edges), from the last frame
 * that was play: over play (the pause screen, the fade into a level) a
 * piece with the same bounds keeps its side, so the HUD still up under the
 * pause panel does not jump to the middle and back. One table is filled
 * while the other is read. */
#define MAX_PLAY_PIECES 128
static struct { float b[4], anchor; } play_pieces[2][MAX_PLAY_PIECES];
static int nplay_pieces[2], play_fill;
/* The small pieces that were a panel's (side_piece), this frame and the
 * last: a panel's lights and meters are where they were, a marker's
 * pieces move with their target. A target over a panel does not take
 * them for its marker's (jsf_widescreen_marker_at). */
#define MAX_PANEL_PARTS 256
static struct { float b[4], anchor; } panel_parts[2][MAX_PANEL_PARTS];
static int npanel_parts[2];
/* the big HUD pieces against a side (side_piece) */
#define MAX_BIG_PIECES 16
static struct { float b[4], anchor; } big_pieces[2][MAX_BIG_PIECES];
static int nbig_pieces[2], big_fill;
/* The frame's screen-space draws, as drawn: which rules a frame is drawn by
 * is known from the frame before, so a new screen's first frame (the pause
 * panel's, a menu's, play's after either) was drawn by the last one's and
 * snapped into place a frame later. At the Swap that finds the change, the
 * frame's 2D is squeezed again by the new rules before it is shown. */
typedef struct {
    uint32_t v0, nv;        /* its vertices in the frame */
    float b[4];             /* bounds, the game's pixels */
    bool full, tex;         /* as wide as the screen; textured */
    bool marker;            /* a target's marker's sprite (hud_marker_draw) */
    float arrow;            /* and its arrow's place (hud_marker_arrow) */
    uint32_t tex0;          /* its texture's address */
    float k, at;            /* the squeeze it got */
} flat_rec;
static flat_rec *flat_recs;
/* The draw being made is a target's marker's (jsf_widescreen_marker_place):
 * hud_anchor puts it with the 3D it marks, never with a panel. */
static bool hud_marker_draw;
/* and, an off-screen arrow's piece, where the arrow is: normalised x of
 * its widget's place on the 4:3 border (NAN: not an arrow's) */
static float hud_marker_arrow = NAN;
static uint32_t nflat_recs, cap_flat_recs;
static void resqueeze_frame(int state);
static void keep_groups_whole(void);

static uint32_t take(uint32_t *v)
{
    uint32_t t = *v;
    *v = 0;
    return t;
}

/* Call a guest __cdecl function taking one pointer argument. */
static void call_guest_cdecl1(uint32_t fn_va, uint32_t arg)
{
    recomp_func_t fn = recomp_lookup_manual(fn_va);

    if (!fn)
        fn = recomp_lookup(fn_va);
    if (!fn) {
        SDL_Log("d3d: vblank callback 0x%08x has no recompiled function", fn_va);
        return;
    }
    g_esp -= 4;
    MEM32(g_esp) = arg;
    g_esp -= 4;
    MEM32(g_esp) = 0;   /* return address; the callee pops it */
    fn();
    g_esp += 4;         /* __cdecl: the caller pops the argument */
}

/* D3DDevice_BlockUntilVerticalBlank(): no arguments.
 *
 * On the console this waits for the GPU's vblank interrupt, whose handler
 * also runs the title's vertical-blank callback. JSRF paced everything from
 * it (a thread waited here and woke the main thread); Orta's game loop does
 * the same through Swap's presentation interval. So this is the frame clock,
 * and the place a different refresh rate will be decided later. */
/* Sleep until the next vblank on the shared timeline; returns its index.
 * Vblanks fall on one fixed timeline and every waiter wakes at the next one,
 * as on hardware. */
/* JSF_FAST=n: vblanks come n times as often, so a debugging run reaches a
 * point of the game sooner (the game is paced on vblanks; sound and other
 * clocks are not, so timing-sensitive behaviour changes). */
static Uint64 vblank_ns(void)
{
    static Uint64 ns;
    if (!ns) {
        const char *e = getenv("JSF_FAST");
        int n = e ? atoi(e) : 1;
        ns = VBLANK_NS / (Uint64)(n > 1 ? n : 1);
    }
    return ns;
}

/* Where the game thread's time goes, summed over the fps line's period:
 * draws (of which vertex programs and fixed-function vertices), the
 * renderer's frame (of which textures), and waiting for vblank. */
enum { PERF_DRAWS, PERF_VSH, PERF_FVF, PERF_PRESENT, PERF_VBLANK, PERF_LOCK, PERF_COUNT };
static Uint64 perf_ns[PERF_COUNT];

int guest_cpu_yield_begin(void);       /* xboxrecomp, patch 0023 */
void guest_cpu_yield_end(int held);

/* JSF_BENCHMARK=1: as fast as the PC goes. The vblank timeline is moved on
 * to the next vblank instead of slept to, so every frame is still one vblank
 * to the game (its logic steps the same way) but frames come as fast as
 * they are made: the game runs faster than real time and its sound and
 * streaming, timed by other clocks, fall out of step. Loading screens wait
 * in real time (wait_vblank_for). For measuring only. */
static bool benchmark(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("JSF_BENCHMARK");
        on = e && atoi(e) != 0;
        if (on)
            SDL_Log("d3d: JSF_BENCHMARK: frames unpaced, the game runs faster than real time");
    }
    return on != 0;
}

static Uint64 skipped_ns;          /* benchmark: vblank time jumped over */

/* Stopped while the options overlay holds the game: vblanks that went on
 * coming had CRI's per-vblank server threads (in JSRF) see the
 * paused mixer's music not advance and drop it. */
static Uint64 vblank_clock(void)
{
    return SDL_GetTicksNS() + skipped_ns - jsf_gfx_paused_ns();
}

/* skip: a frame's own wait (Swap), which benchmark mode moves past instead
 * of sleeping. Other waits stay in real time: loading screens wait for
 * vblanks in a loop while other threads load, and must let them run. */
static Uint64 wait_vblank_for(bool skip)
{
    Uint64 now, index, at;

    if (jsf_gfx_paused()) {     /* no vblank comes while the overlay is open */
        int held = guest_cpu_yield_begin();
        while (jsf_gfx_paused())
            SDL_Delay(5);
        guest_cpu_yield_end(held);
    }
    now = vblank_clock();

    if (!epoch)
        epoch = now;
    if (now < epoch)            /* never before vblank 0 (see current_vblank) */
        now = epoch;
    index = (now - epoch) / vblank_ns() + 1;
    at = epoch + index * vblank_ns();
    if (at > now && skip && benchmark()) {
        skipped_ns += at - now;
    } else if (at > now) {
        /* A kernel wait on the console: the other threads run meanwhile
         * (the guest CPU lock, see guest.c). */
        int held = guest_cpu_yield_begin();
        Uint64 back;
        SDL_DelayPrecise(at - now);
        back = SDL_GetTicksNS();
        guest_cpu_yield_end(held);
        /* Taking the guest CPU back: another guest thread (sound,
         * streaming) may still be running when the vblank comes, and the
         * game waits for it -- counted apart, it was in "vblank wait". */
        perf_ns[PERF_LOCK] += SDL_GetTicksNS() - back;
        perf_ns[PERF_VBLANK] += vblank_clock() - now;   /* same clock as now (benchmark) */
    }
    return index;
}

static Uint64 wait_vblank(void)
{
    return wait_vblank_for(false);
}

/* A clock read before epoch would wrap to a vblank so far ahead that Swap
 * then waits for it for good: count it as vblank 0. */
static Uint64 current_vblank(void)
{
    Uint64 now = vblank_clock();

    return epoch && now > epoch ? (now - epoch) / vblank_ns() : 0;
}

/* The title's vertical-blank callback (SetVerticalBlankCallback), which the
 * console's vblank interrupt runs every vblank, whether anyone waits or not.
 * Nothing interrupts the recompiled code, so it runs from the waits here:
 * once for each vblank since it last ran, as the interrupt would have (a
 * title that counts vblanks with it, as pd1 does, sees them all); more than
 * a second behind, only the latest. Whoever reaches a vblank first runs it.
 * Orta registers no callback. */
static void run_vblank_callbacks(Uint64 index)
{
    for (;;) {
        int prev = SDL_GetAtomicInt(&last_called);
        Uint64 next;
        uint32_t dev, cb;

        if ((Uint64)prev >= index)
            return;
        next = index - (Uint64)prev > 60 ? index : (Uint64)prev + 1;
        if (!SDL_CompareAndSwapAtomicInt(&last_called, prev, (int)next))
            continue;
        dev = MEM32(D3D_DEVICE_PTR);
        cb = dev ? MEM32(dev + DEV_VBLANK_CALLBACK) : 0;
        if (cb) {
            if (!vblank_data)
                vblank_data = xbox_HeapAlloc(12, 4);
            if (vblank_data) {
                MEM32(vblank_data + 0) = (uint32_t)next;   /* VBlank */
                MEM32(vblank_data + 4) = 0;                /* Swap */
                MEM32(vblank_data + 8) = 0;                /* Flags */
                call_guest_cdecl1(cb, vblank_data);
            }
        }
        if (next <= 3 || next % 600 == 0)
            SDL_Log("d3d: vblank %llu", (unsigned long long)next);
    }
}

/* Wait for the next vblank and run what the interrupt would have. Also for
 * a title's own vblank waits (src/pd1/). */
void jsf_d3d_vblank_wait(void)
{
    run_vblank_callbacks(wait_vblank());
    jsf_guest_tib_watch();
    /* Loading screens and movies wait here for seconds without a Swap: keep
     * the window answering (Windows marks it "Not Responding" otherwise). */
    if (!jsf_gfx_pump_events()) {
        SDL_Log("d3d: window closed");
        exit(0);
    }
}

void sub_00226A70(void)
{
    jsf_d3d_vblank_wait();
    g_esp += 4;
}

/* Direct3D_CreateDevice(Adapter, DeviceType, hFocusWindow, BehaviorFlags,
 *                       pPresentationParameters, ppDevice)
 *
 * The XDK's own CreateDevice still runs: it builds the device structure the
 * rest of the library and the game's inline code read. We open our window
 * at the back buffer size the game asked for. */
extern void sub_0022B8E0_gen(void);
void sub_0022B8E0(void)
{
    uint32_t pp = MEM32(g_esp + 20);
    int w = pp ? (int)MEM32(pp + 0) : 640, h = pp ? (int)MEM32(pp + 4) : 480;

    if (w <= 0 || h <= 0)
        w = 640, h = 480;
    /* FullScreen_PresentationInterval: how many vblanks each Swap waits. */
    if (pp) {
        uint32_t interval = MEM32(pp + 48);
        swap_interval = interval == 0x80000000u ? 0          /* IMMEDIATE */
                      : interval == 0 ? 1                    /* DEFAULT = ONE */
                      : (int)(interval & 0xF);
    }
    SDL_Log("d3d: CreateDevice, back buffer %dx%d, presentation interval %d", w, h, swap_interval);
    if (pp)     /* D3DPRESENT_PARAMETERS: BackBufferFormat +8, MultiSampleType +16, Flags +36 */
        SDL_Log("d3d: back buffer format 0x%x, multisample 0x%x, flags 0x%x", MEM32(pp + 8), MEM32(pp + 16),
                MEM32(pp + 36));
    if (!jsf_gfx_init(w, h)) {
        /* No picture can come: say so rather than leave a black screen
         * with sound (the log has SDL's reasons, "gfx:" lines). */
        char msg[512];
        snprintf(msg, sizeof msg, "The graphics could not start on this device's GPU, so the game cannot "
                 "show anything (%s).\n\nJedi Starfighter Recomp needs Vulkan 1.1. The log has the details.", SDL_GetError());
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Jedi Starfighter Recomp", msg, NULL);
        exit(1);
    }
    sub_0022B8E0_gen();
    note_backbuffers();
}

/* D3DDevice_Clear(Count, pRects, Flags, Color, Z, Stencil) */
void sub_0022AEB0(void)
{
    uint32_t count = MEM32(g_esp + 4), flags = MEM32(g_esp + 12);
    uint32_t color = MEM32(g_esp + 16), zbits = MEM32(g_esp + 20), stencil = MEM32(g_esp + 24);
    float z;

    memcpy(&z, &zbits, sizeof z);
    if (count) {
        static int warned;
        if (!warned++)
            SDL_Log("d3d: Clear with %u rectangles: clearing the whole target for now", count);
    }
    jsf_gfx_clear(flags, color, z, stencil);
    g_eax = 0;
    g_esp += 4 + 24;
}

/* JSF_PEEK=VA:N[,VA:N...] (hex VA, dword count) logs guest memory with the
 * frame-rate line, for bring-up. */
static void peek_guest(void)
{
    const char *e = getenv("JSF_PEEK");
    while (e && *e) {
        char *end;
        uint32_t va = (uint32_t)strtoul(e, &end, 16), n = 1;
        if (*end == ':')
            n = (uint32_t)strtoul(end + 1, &end, 0);
        for (uint32_t i = 0; i < n; i += 8) {
            char line[128];
            int len = SDL_snprintf(line, sizeof line, "peek %08X:", va + i * 4);
            for (uint32_t j = i; j < n && j < i + 8; j++)
                len += SDL_snprintf(line + len, sizeof line - len, " %08X", MEM32(va + j * 4));
            SDL_Log("%s", line);
        }
        e = *end == ',' ? end + 1 : NULL;
    }
}

/* 21:9, HUD Edges (hud_squeeze): whether the frame is a menu's or a
 * cutscene's, not gameplay's; Edges then leaves the sprites in the middle:
 * a menu's cursor in a corner is not the radar, and a line of subtitles is
 * several draws that Edges would pull apart.
 *
 * A cutscene: its bars were drawn this frame or the one before
 * (cutscene_bars; the frame before as some sprites come before them).
 * A menu: a backdrop -- a sprite of the HUD routine over the whole screen,
 * textured or dark (the pause menu's dimming, the results screen's map) --
 * in each of the last 4 frames (Jedi Starfighter; Orta took 20). A flash in play is one too, briefly:
 * episode 1's lightning covers the screen for 11 to 14 frames every few
 * seconds, at times nearly black, with the HUD on it. So a menu's cursor
 * is at the side for a third of a second as the menu opens. Swap counts
 * the frames. */
static bool hud_bars_frame, hud_bars_before, hud_backdrop_frame;
static int hud_backdrop_run;        /* frames in a row with a backdrop, to the last Swap */
static char hud_menu_why[96];       /* the last backdrop or the bars, for the log */

static bool hud_menu(void)
{
    return hud_bars_frame || hud_bars_before || hud_backdrop_run >= 4;
}

/* The log says when Edges stops and starts moving the HUD (at most 40
 * lines a run), and what stopped it. At Swap, for the next frame. */
static void hud_menu_log(void)
{
    static bool was;
    static int n;
    bool now = hud_menu();

    if (now == was || !jsf_settings_get()->hud_edges || !jsf_widescreen_active())
        return;
    was = now;
    if (n++ < 40)
        SDL_Log("widescreen: HUD Edges %s at frame %llu%s%s", now ? "off" : "on",
                (unsigned long long)jsf_gfx_frame_count(), now ? ": " : "", now ? hud_menu_why : "");
}

/* D3DDevice_Swap(Flags): the end of a frame. Like the console, it shows the
 * frame at a vblank, waiting for as many as the presentation interval asks
 * since the previous one. */
void sub_0022ADF0(void)
{
    static Uint64 last_vblank;
    uint64_t n;

    jsf_guest_tib_watch();
    nhud_boxes = 0;
    scene_draws_last = scene_draws;
    scene_draws = 0;
    flat_draws_last = flat_draws;
    flat_draws = 0;
    {
        int n = 0;
        for (int r = 0; r < COVER_H; r++)
            for (uint32_t m = cover_cells[r]; m; m &= m - 1)
                n++;
        flat_area_last = (float)n / (float)(COVER_W * COVER_H);
        memset(cover_cells, 0, sizeof cover_cells);
    }
    jsf_widescreen_frame();     /* the aspect setting changed between 16:9 and 21:9 */
    hud_bars_before = hud_bars_frame;
    hud_bars_frame = false;
    hud_backdrop_run = hud_backdrop_frame ? hud_backdrop_run + 1 : 0;
    hud_backdrop_frame = false;
    hud_menu_log();
    /* A screen of its own (a menu, the briefing) is drawn and shown at 4:3. */
    {
        static bool was;
        static int logged;
        /* What the frame is, from the one before: 0 play; 1 a screen over
         * play -- its 2D panels cover half the screen or more, the level's
         * 3D behind (the pause menu, the briefing between missions):
         * overlay_screen -- the loading screen's briefing too (one 3D draw
         * at first, then the level's): it does not snap from one to the
         * other; 2 a screen of its own -- screen-space draws and no
         * depth-tested 3D at all (the menus): drawn and shown at 4:3.
         * Views (frustums built) are only logged. */
        static int state, streak;
        static const char *const names[3] = { "widescreen again", "a screen over play, its 2D squeezed",
                                              "a static menu, shown at 4:3" };
        unsigned views = jsf_widescreen_take_frustums();
        /* over play: in at half the screen covered, out below a third
         * (play's HUD covers about a fifth, the pause screen all of it),
         * so both ways switch at once and still never flicker */
        /* over play, a frame of few flat draws still covering a third
         * stays over play (the credits draw 3 and 18 in turn) */
        int now = jsf_settings_get()->aspect == JSF_ASPECT_4_3 ||
                  (flat_draws_last < 4 && !(state == 1 && flat_area_last >= 0.33f)) ? 0
                : scene_draws_last == 0 ? 2
                : flat_area_last >= (state == 1 ? 0.33f : 0.5f) ? 1 : 0;
        /* at once both ways: a delay drew the pause panel's first frames,
         * and play's first frames after it, by the other's rules, then
         * snapped */
        streak = now == state ? 0 : streak + 1;
        if (now != state && jsf_settings_get()->aspect != JSF_ASPECT_4_3)
            resqueeze_frame(now);
        if (now == 0)           /* play: over play the panels keep play's sides from memory */
            keep_groups_whole();
        nflat_recs = 0;
        if (streak >= 1 || jsf_settings_get()->aspect == JSF_ASPECT_4_3) {
            if (now != state && logged++ < 40)
                SDL_Log("widescreen: %s at frame %llu (the frame before: %u depth-tested 3D draws, %u flat ones "
                        "covering %.0f%% of the screen, %u views)", names[now],
                        (unsigned long long)jsf_gfx_frame_count(), scene_draws_last, flat_draws_last,
                        100.0f * flat_area_last, views);
            state = now;
            streak = 0;
        }
        /* this frame drawn as play and play by its own draws: its pieces
         * are the ones to keep (the pause panel's first frame is drawn as
         * play, and is not) */
        if (!overlay_screen && now == 0 && jsf_widescreen_active())
            play_fill ^= 1;
        nplay_pieces[play_fill] = 0;
        jsf_widescreen_set_menu(state == 2);
        overlay_screen = state == 1;
        /* the next frame's big pieces (after keep_groups_whole read this one's) */
        big_fill ^= 1;
        nbig_pieces[big_fill] = 0;
        npanel_parts[big_fill] = 0;
        was = state == 2;
    }
    if (swap_interval > 0) {
        while (current_vblank() < last_vblank + (Uint64)swap_interval)
            wait_vblank_for(true);
        last_vblank = current_vblank();
        if (!benchmark())
            jsf_gfx_set_frame_time(epoch + last_vblank * vblank_ns() + jsf_gfx_paused_ns());   /* real time */
    }

    {
        Uint64 t = SDL_GetTicksNS();
        bool open = jsf_gfx_present();
        perf_ns[PERF_PRESENT] += SDL_GetTicksNS() - t;
        if (!open) {
            SDL_Log("d3d: window closed");
            exit(0);
        }
    }
    n = jsf_gfx_frame_count();
    {
        /* JSF_STALL=FRAME:MS stalls the game thread once, for testing how the
         * title copes with the host pausing it (window moves, disk). */
        const char *st = getenv("JSF_STALL");
        if (st && (Uint64)strtoull(st, NULL, 10) == n && strchr(st, ':')) {
            SDL_Log("d3d: stalling %s ms at frame %llu", strchr(st, ':') + 1, (unsigned long long)n);
            SDL_Delay((Uint32)atoi(strchr(st, ':') + 1));
        }
    }
    if (n <= 3)
        SDL_Log("d3d: Swap, frame %llu", (unsigned long long)n);
    {
        /* Measured frame rate, in vblanks per frame, every 5 seconds. */
        static Uint64 t0, f0, v0;
        Uint64 now = SDL_GetTicksNS();
        if (!t0)
            t0 = now, f0 = n, v0 = current_vblank();
        else if (now - t0 >= 5 * SDL_NS_PER_SECOND) {
            double fps = (double)(n - f0) * SDL_NS_PER_SECOND / (double)(now - t0);
            SDL_Log("d3d: %.2f fps (%.2f vblanks per frame), frame %llu; draws %d, drawn %d, dropped %d", fps,
                    (double)(current_vblank() - v0) / (double)(n - f0), (unsigned long long)n,
                    take(&draws_called), take(&draws_drawn), take(&draws_dropped));
            {
                double k = 1e-6 * SDL_NS_PER_SECOND / (double)(now - t0);   /* ns -> ms per second */
                Uint64 tex = jsf_gfx_take_texture_ns();
                uint32_t made;
                Uint64 pipe = jsf_gfx_take_pipeline_ns(&made);
                Uint64 gpu = jsf_gfx_take_swap_wait_ns();
                Uint64 known = perf_ns[PERF_DRAWS] + perf_ns[PERF_PRESENT] + perf_ns[PERF_VBLANK];
                Uint64 span = now - t0;
                SDL_Log("d3d: ms per second: draws %.0f (vertex programs %.0f, fixed-function vertices %.0f), "
                        "renderer %.0f (textures %.0f, new pipelines %.0f, waiting for the GPU %.0f), vblank wait %.0f "
                        "(of it waiting for other game threads %.0f), the rest (game code) %.0f",
                        perf_ns[PERF_DRAWS] * k, perf_ns[PERF_VSH] * k, perf_ns[PERF_FVF] * k,
                        perf_ns[PERF_PRESENT] * k, tex * k, pipe * k, gpu * k, perf_ns[PERF_VBLANK] * k,
                        perf_ns[PERF_LOCK] * k,
                        span > known ? (span - known) * k : 0.0);
                if (made)
                    SDL_Log("d3d: %u new pipelines made in the last %.1f s", made, (double)span / 1e9);
                {
                    uint32_t own, interp, pm, pf, pp, bgp;
                    double pms, bgms;
                    jsf_gfx_take_vsh_counts(&own, &interp, &bgp, &bgms);
                    jsf_vsh_spec_counts(&pm, &pf, &pp, &pms);
                    if (own || interp || bgp)
                        SDL_Log("d3d: GPU vertex program draws: %u on their own shaders, %u interpreted; "
                                "programs made %u (%u failed, %u to come), %.0f ms in all; "
                                "%u of their pipelines made in the background (%.0f ms)",
                                own, interp, pm, pf, pp, pms, bgp, bgms);
                }
                {
                    uint32_t pc[4], drawn, dropped;
                    double fr = (double)(n - f0);
                    jsf_gfx_take_pass_counts(pc);
                    jsf_gfx_take_frame_counts(&drawn, &dropped);
                    if (fr > 0)
                        SDL_Log("d3d: per frame: %.1f render passes, %.1f multisample seeds, %.1f snapshots, "
                                "%.1f copies; on screen %.1f fps, %u frames not drawn",
                                pc[0] / fr, pc[1] / fr, pc[2] / fr, pc[3] / fr,
                                drawn * 1e9 / (double)(now - t0), dropped);
                }
                memset(perf_ns, 0, sizeof perf_ns);
            }
            t0 = now, f0 = n, v0 = current_vblank();
            peek_guest();
        }
    }
    g_eax = 0;
    g_esp += 4 + 4;
}

/* D3D8 CDevice::KickOff (thiscall, the device in ecx): hand the push buffer
 * written so far to the GPU. Before writing DMA PUT it asks the frame
 * buffer interface to flush (sets 0x10000 in NV2A 0x100410) and spins until
 * the GPU clears the bit -- here, until xboxrecomp's register thread gets
 * round to it, which cost the game thread most of a core in spinning. No
 * GPU reads this push buffer (our renderer draws from the D3D calls), so the
 * flush is done as soon as asked: the same writes, without the wait. The
 * rare path (device flag 0x2000) and the library's synchronous mode
 * (0x00234508, waiting for IsBusy) stay the original code. 4361 keeps the
 * GPU's channel registers at +0x2264 (4928: +0x23BC) and masks DMA PUT to
 * 27 bits (4928: 28). */
extern void sub_0022C760_gen(void);
void sub_0022C760(void)
{
    uint32_t dev = g_ecx, put;

    if ((MEM32(dev + 8) & 0x2000) || MEM32(0x00234508u)) {
        sub_0022C760_gen();
        return;
    }
    put = (MEM32(dev + 8) & 4) ? MEM32(dev + 0x35C) : MEM32(dev);
    MEM32(dev + 0x2C) = put;
    MEM32(MEM32(dev + 0x2264) + 0x40) = put & 0x07FFFFFFu;     /* DMA PUT */
    g_eax = 0;              /* registers as the original leaves them */
    g_ecx = put;
    g_edx = dev;
    g_esp += 4;
}

/* D3D_BlockOnTime(Time, Flags): every GPU wait in the library comes here
 * ("has the GPU got past push-buffer time T yet?"). Our renderer copies what
 * it needs at draw time and presents synchronously, so the GPU is never
 * behind: the answer is always yes. */
void sub_0022C900(void)
{
    g_esp += 4 + 8;
}

/* Tracing hook for the generated entry hooks in d3d_calltrace.c.
 * JSF_D3D_TRACE=first-last logs every Direct3D call made during those frames
 * (JSF_D3D_TRACE=1 means frames 0-2): name, stack arguments, ecx and edx
 * (some XDK functions are __fastcall). */
void d3d_trace_call(uint32_t va, const char *name, int args)
{
    static int parsed;
    static uint64_t first, last;
    uint64_t frame;
    char line[512];
    int len;

    if (!parsed) {
        const char *v = getenv("JSF_D3D_TRACE");
        parsed = 1;
        if (v && *v && *v != '0') {
            parsed = 2;
            first = 0, last = 2;
            if (strchr(v, '-'))
                first = strtoull(v, NULL, 10), last = strtoull(strchr(v, '-') + 1, NULL, 10);
        }
    }
    if (parsed != 2)
        return;
    frame = jsf_gfx_frame_count();
    if (frame < first || frame > last)
        return;
    len = snprintf(line, sizeof line, "d3d %llu: %s(", (unsigned long long)frame, name);
    for (int i = 0; i < args && len < (int)sizeof line - 16; i++)
        len += snprintf(line + len, sizeof line - (size_t)len, "%s0x%x", i ? ", " : "", MEM32(g_esp + 4 + 4 * i));
    snprintf(line + len, sizeof line - (size_t)len, ") ecx=0x%x edx=0x%x [0x%08x] from 0x%08x", g_ecx, g_edx, va,
             MEM32(g_esp));
    SDL_Log("%s", line);
}

/* ── State capture ────────────────────────────────────────────────────────
 * The XDK's own setters still run (wrapped below), so the library's
 * bookkeeping and its state tables stay exactly as on the console; we only
 * note what each draw needs. Render and texture-stage states are read from
 * the library's tables at draw time (D3D__RenderState, D3D__TextureState),
 * which also covers the game's inline writes to them. */

#define RS_BASE 0x00234718u   /* D3D__RenderState[] */
#define TS_BASE 0x00234518u   /* D3D__TextureState[4][32] */
#define RS(i)    MEM32(RS_BASE + 4u * (i))
#define TS(s, i) MEM32(TS_BASE + 128u * (s) + 4u * (i))

/* D3DRENDERSTATETYPE (XDK 4361), as far as used here: 4134's numbering
 * (JSRF's), not 4928's (Orta's).
 *
 * Simple states 0-81 (SetRenderStateNotInline, 0x00227C60, sends any state
 * below 82 through the encode table at 0x00282E80). Deferred states start
 * at 82 (XbSymbolDatabase's D3DRS_FogEnable is RS_BASE + 4*82): Orta's - 10;
 * D3D_LazySetPointParams (0x0022FF00) reads the point states at 106-113
 * (Orta's 116-123). Complex states start at 117 (PSTextureModes) and are
 * Orta's - 19, each checked against the address its setter writes:
 * FogColor 119, ZEnable 124, StencilEnable 125, StencilFail 126, CullMode
 * 128, TextureFactor 129, ZBias 130, ShadowFunc 137. */
enum {
    RS_ZFUNC = 57, RS_ALPHAFUNC = 58, RS_ALPHABLENDENABLE = 59, RS_ALPHATESTENABLE = 60,
    RS_ALPHAREF = 61, RS_SRCBLEND = 62, RS_DESTBLEND = 63, RS_ZWRITEENABLE = 64,
    RS_COLORWRITEENABLE = 67, RS_STENCILZFAIL = 68, RS_STENCILPASS = 69, RS_STENCILFUNC = 70,
    RS_STENCILREF = 71, RS_STENCILMASK = 72, RS_STENCILWRITEMASK = 73, RS_BLENDOP = 74,
    RS_POLYGONOFFSETZSLOPESCALE = 77, RS_POLYGONOFFSETZOFFSET = 78, RS_SOLIDOFFSETENABLE = 81,
    RS_FOGENABLE = 82, RS_FOGTABLEMODE = 83, RS_FOGSTART = 84, RS_FOGEND = 85, RS_FOGDENSITY = 86,
    RS_LIGHTING = 92, RS_SPECULARENABLE = 93, RS_COLORVERTEX = 95,
    RS_SPECULARMATERIALSOURCE = 100, RS_DIFFUSEMATERIALSOURCE = 101,
    RS_AMBIENTMATERIALSOURCE = 102, RS_EMISSIVEMATERIALSOURCE = 103, RS_AMBIENT = 105,
    RS_POINTSIZE = 106, RS_POINTSIZE_MIN = 107, RS_POINTSPRITEENABLE = 108,
    RS_POINTSCALEENABLE = 109, RS_POINTSCALE_A = 110, RS_POINTSIZE_MAX = 113,
    RS_FOGCOLOR = 119,
    RS_ZENABLE = 124, RS_STENCILENABLE = 125, RS_STENCILFAIL = 126, RS_CULLMODE = 128,
    RS_TEXTUREFACTOR = 129,
    RS_SHADOWFUNC = 137,    /* SetRenderState_ShadowFunc (0x00227E40) writes RS_BASE + 4*137 */
};
/* D3DDevice_SetRenderState_Simple(method in ecx, value in edx): writes one
 * NV2A method to the push buffer. The XDK's inline SetRenderState stores the
 * value in D3D__RenderState before calling it, but Orta's renderer object calls
 * it directly (0x00279C70 sets COLORWRITEENABLE this way, others blending and
 * the depth test), so the table we read at draw time never saw those states:
 * blending stayed off and text boxes came out opaque. Record the value under
 * the state whose method it is, from the XDK's own encode table (states 57-83;
 * the values of simple states are the NV2A ones). */
/* 4361's encode table is indexed from state 0 (Orta's 4928 table began at
 * 57); the simple states end at 81 (4928 added 82 and 83). */
#define RS_ENCODE 0x00282E80u
void sub_00227C30_enter(void)
{
    static uint32_t method[81 + 1];
    static bool ready;

    d3d_trace_call(0x00227C30u, "D3DDevice_SetRenderState_Simple", 0);
    if (!ready) {
        for (int i = 57; i <= 81; i++)
            method[i] = MEM32(RS_ENCODE + 4u * (uint32_t)i);
        ready = true;
    }
    for (int i = 57; i <= 81; i++)
        if (method[i] == g_ecx) {
            RS(i) = g_edx;
            return;
        }
}

/* D3DTEXTURESTAGESTATETYPE: as in 4134 and 4928 (SetTextureState_
 * TexCoordIndex, 0x00228360, writes index 28). */
enum {
    TSS_ADDRESSU = 0, TSS_ADDRESSV = 1, TSS_MAGFILTER = 3, TSS_MINFILTER = 4, TSS_MIPFILTER = 5,
    TSS_COLOROP = 12, TSS_COLORARG0 = 13, TSS_COLORARG1 = 14, TSS_COLORARG2 = 15,
    TSS_ALPHAOP = 16, TSS_ALPHAARG0 = 17, TSS_ALPHAARG1 = 18, TSS_ALPHAARG2 = 19,
    TSS_RESULTARG = 20, TSS_TEXTURETRANSFORMFLAGS = 21, TSS_BUMPENVMAT00 = 22,
    TSS_TEXCOORDINDEX = 28,
};
/* D3DTRANSFORMSTATETYPE on the Xbox: VIEW 0, PROJECTION 1, TEXTURE0-3 2-5,
 * WORLD 6, WORLD1-3 7-9. */
enum { TS_VIEW = 0, TS_PROJECTION = 1, TS_TEXTURE0 = 2, TS_WORLD = 6, TS_COUNT = 10 };

static struct {
    uint32_t tex[4];
    uint32_t vb, stride;          /* stream 0 */
    uint32_t vbs[16], strides[16];
    uint32_t ib, base_vertex;
    uint32_t vshader;
    uint32_t pshader;             /* SetPixelShader handle; 0 = fixed function */
    float    mat[TS_COUNT][16];
    float    material[4][4];      /* D3DMATERIAL8: diffuse, ambient, specular, emissive */
    float    power;
    bool     have_viewport;
    uint32_t vp_x, vp_y, vp_w, vp_h;
    float    vp_minz, vp_maxz;
} st;

static void ident(float *m)
{
    memset(m, 0, 16 * sizeof *m);
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

static void state_init(void)
{
    static bool done;
    if (done)
        return;
    done = true;
    for (int i = 0; i < TS_COUNT; i++)
        ident(st.mat[i]);
}

#define WRAP_BEGIN(n) uint32_t a[n]; for (int i_ = 0; i_ < (n); i_++) a[i_] = MEM32(g_esp + 4 + 4 * i_)

/* ── Render targets ───────────────────────────────────────────────────────
 * The back and front buffers are surface objects the library creates in
 * CreateDevice and sets as the target before the game asks for them (4928
 * keeps them in the device, at DEV_BACKBUFFERS; JSRF's 4134 had them in its
 * data), plus whatever GetBackBuffer2 hands out. Our Swap never rotates
 * buffers, so they stay put. Any other surface set as a target is drawn on
 * the GPU (see jsf_gfx_set_target). D3DSurface: Common, Data +4, Lock +8,
 * Format +0xC, Size +0x10, Parent +0x14. */

#define MAX_BACKBUFFERS 8
static uint32_t backbuffers[MAX_BACKBUFFERS];
static int nbackbuffers;
static jsf_surface cur_rt;                           /* data 0: back buffer */
static uint32_t cur_zformat;                         /* D3DFORMAT of the depth surface */

static void note_backbuffer(uint32_t surf)
{
    if (!surf)
        return;
    for (int i = 0; i < nbackbuffers; i++)
        if (backbuffers[i] == surf)
            return;
    if (nbackbuffers < MAX_BACKBUFFERS) {
        backbuffers[nbackbuffers++] = surf;
        SDL_Log("d3d: back buffer %d: surface 0x%08x data 0x%08x", nbackbuffers - 1, surf, MEM32(surf + 4));
    }
}

/* After CreateDevice: the buffers it made. CreateDevice also set the back
 * buffer as the target, through our SetRenderTarget, before it was known
 * to be one; re-resolve the target now. */
static void note_backbuffers(void)
{
    uint32_t dev = MEM32(D3D_DEVICE_PTR);
    for (uint32_t i = 0; dev && i < 3; i++)
        note_backbuffer(MEM32(dev + DEV_BACKBUFFERS + 4 * i));
    for (int i = 0; cur_rt.data && i < nbackbuffers; i++)
        if (MEM32(backbuffers[i] + 4) == cur_rt.data) {
            memset(&cur_rt, 0, sizeof cur_rt);
            jsf_gfx_set_target(&cur_rt);
            break;
        }
}

static void target_size(int *w, int *h)
{
    jsf_gfx_surface_size(&cur_rt, w, h);
}

static jsf_surface surface_of(uint32_t surf)
{
    jsf_surface s = { 0, 0, 0 };

    if (!surf)
        return s;
    for (int i = 0; i < nbackbuffers; i++)
        if (backbuffers[i] == surf || MEM32(backbuffers[i] + 4) == MEM32(surf + 4))
            return s;
    s.data = MEM32(surf + 4);
    s.format_word = MEM32(surf + 0xC);
    s.size_word = MEM32(surf + 0x10);
    return s;
}

/* D3DDevice_GetBackBuffer(BackBuffer, Type, ppBackBuffer): 4361 stores
 * the surface through the pointer, as 4134 did (4928's GetBackBuffer2
 * returned it). */
extern void sub_002270E0_gen(void);
void sub_002270E0(void)
{
    WRAP_BEGIN(3);
    sub_002270E0_gen();
    if (a[2])
        note_backbuffer(MEM32(a[2]));
}

/* D3DDevice_SetRenderTarget(pRenderTarget, pNewZStencil). NULL keeps the
 * current color target; the depth surface goes to the renderer each time,
 * since a depth-only pass is keyed by it (a shadow map). */
extern void sub_00226BB0_gen(void);
void sub_00226BB0(void)
{
    WRAP_BEGIN(2);
    {
        jsf_surface z = surface_of(a[1]);
        jsf_gfx_set_depth(&z);
        cur_zformat = a[1] ? (z.format_word >> 8) & 0xFF : 0;
    }
    if (a[0])
        cur_rt = surface_of(a[0]);
    jsf_gfx_set_target(&cur_rt);
    if (getenv("JSF_D3D_TRACE"))
        SDL_Log("d3d: SetRenderTarget 0x%08x data 0x%08x format 0x%08x size 0x%08x, depth 0x%08x",
                a[0], cur_rt.data, cur_rt.format_word, cur_rt.size_word, a[1] ? MEM32(a[1] + 4) : 0);
    sub_00226BB0_gen();     /* also resets the viewport to the target */
}

#if 0   /* not found in Jedi Starfighter's XBE yet: the address is Orta's */
/* D3DDevice_CopyRects(pSourceSurface, pSourceRectsArray, cRects,
 *                     pDestinationSurface, pDestPointsArray): RECTs are
 * {left, top, right, bottom}, POINTs {x, y}; no stretching. */
extern void orta_sub_002AE0C0_gen(void);
void orta_sub_002AE0C0(void)
{
    jsf_surface src, dst;
    uint32_t n;

    WRAP_BEGIN(5);
    src = surface_of(a[0]);
    dst = surface_of(a[3]);
    n = a[1] ? a[2] : 1;
    for (uint32_t i = 0; i < n && i < 64; i++) {
        int x = 0, y = 0, w, h, dx, dy;
        if (a[1]) {
            uint32_t r = a[1] + 16 * i;
            x = (int)MEM32(r);
            y = (int)MEM32(r + 4);
            w = (int)MEM32(r + 8) - x;
            h = (int)MEM32(r + 12) - y;
        } else {
            jsf_gfx_surface_size(&src, &w, &h);
        }
        dx = a[4] ? (int)MEM32(a[4] + 8 * i) : x;
        dy = a[4] ? (int)MEM32(a[4] + 8 * i + 4) : y;
        if (getenv("JSF_D3D_TRACE"))
            SDL_Log("d3d: CopyRects 0x%08x -> 0x%08x (%d,%d %dx%d) at %d,%d",
                    src.data, dst.data, x, y, w, h, dx, dy);
        jsf_gfx_copy_rect(&src, &dst, x, y, w, h, dx, dy);
    }
    orta_sub_002AE0C0_gen();
}

#endif

/* ── Fixed-function lighting state ─────────────────────────────────────── */

static void unpack_d3dcolor(uint32_t c, float out[4]);
static uint32_t pack_color(const float *c);

/* D3DDevice_SetMaterial(pMaterial) */
extern void sub_00226990_gen(void);
void sub_00226990(void)
{
    WRAP_BEGIN(1);
    sub_00226990_gen();
    if (a[0]) {
        for (int i = 0; i < 16; i++) {
            uint32_t v = MEM32(a[0] + 4 * i);
            memcpy(&st.material[i / 4][i % 4], &v, 4);
        }
        {
            uint32_t v = MEM32(a[0] + 64);
            memcpy(&st.power, &v, 4);
        }
    }
}

/* D3DDevice_LightEnable(Index, bEnable) */
extern void sub_002274B0_gen(void);
void sub_002274B0(void)
{
    WRAP_BEGIN(2);
    {   /* JSF_LIGHT_TRACE=1: log each call with the code addresses on the
         * stack above it (the callers), to see who switches lights. */
        static int trace = -1;
        if (trace < 0)
            trace = getenv("JSF_LIGHT_TRACE") != NULL;
        if (trace) {
            char line[256];
            int len = SDL_snprintf(line, sizeof line, "light: frame %llu LightEnable(%u, %u) from",
                                   (unsigned long long)jsf_gfx_frame_count(), a[0], a[1]);
            for (uint32_t k = 0, found = 0; k < 64 && found < 6 && len < 220; k++) {
                uint32_t w = MEM32(g_esp + 4 * k);
                if (w >= 0x00011000u && w < 0x002267E0u) {   /* game code */
                    len += SDL_snprintf(line + len, sizeof line - len, " %08x", w);
                    found++;
                }
            }
            SDL_Log("%s", line);
        }
    }
    sub_002274B0_gen();
}

/* The lights switched on, as the device keeps them: LightEnable links each
 * one into a list (any index; Orta uses 0-9 and 33-35), and each entry
 * starts with the D3DLIGHT8 SetLight stored. Like the library's upload, at
 * most 8. Returns how many were written to out. */
static int enabled_lights(uint32_t out[8])
{
    uint32_t dev = MEM32(D3D_DEVICE_PTR), l;
    int n = 0;

    if (!dev)
        return 0;
    for (l = MEM32(dev + DEV_ENABLED_LIGHTS); l && n < 8; l = MEM32(l + 0x8C))
        out[n++] = l;
    return n;
}

static float lf(uint32_t bits)
{
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

/* Direct3D fixed-function lighting for one vertex, world-space position p
 * and normal n (unit, or zero without normals): emissive + global ambient
 * x ambient + per light (ambient + diffuse N.L) x attenuation, with
 * material colors taken from the vertex where the material sources say
 * so. Specular highlights are not computed. Returns a D3DCOLOR. */
static uint32_t light_vertex(const float p[3], const float n[3], uint32_t vdiffuse, uint32_t vspecular,
                             bool has_diffuse, bool has_specular, const uint32_t *lights, int nlights)
{
    float mat[4][4], amb[4], out[4];
    bool cv = RS(RS_COLORVERTEX) != 0;
    static const int src_rs[4] = { RS_DIFFUSEMATERIALSOURCE, RS_AMBIENTMATERIALSOURCE,
                                   RS_SPECULARMATERIALSOURCE, RS_EMISSIVEMATERIALSOURCE };

    memcpy(mat, st.material, sizeof mat);
    for (int k = 0; k < 4; k++) {
        uint32_t src = RS(src_rs[k]);   /* D3DMCS_MATERIAL 0, COLOR1 1, COLOR2 2 */
        if (cv && src == 1 && has_diffuse)
            unpack_d3dcolor(vdiffuse, mat[k]);
        else if (cv && src == 2 && has_specular)
            unpack_d3dcolor(vspecular, mat[k]);
    }
    unpack_d3dcolor(RS(RS_AMBIENT), amb);
    for (int c = 0; c < 3; c++)
        out[c] = mat[3][c] + amb[c] * mat[1][c];
    for (int i = 0; i < nlights; i++) {
        uint32_t L[26], type;
        float ldir[3], att = 1.0f, ndotl;

        for (int k = 0; k < 26; k++)
            L[k] = MEM32(lights[i] + 4 * k);
        type = L[0];
        /* D3DLIGHT8 in words: Type 0, Diffuse 1-4, Specular 5-8, Ambient 9-12,
         * Position 13-15, Direction 16-18, Range 19, Falloff 20,
         * Attenuation0-2 21-23, Theta 24, Phi 25. */
        if (type == 3) {                          /* directional */
            /* The library normalizes it on upload (0x002B8055). */
            float len = 0;
            for (int c = 0; c < 3; c++) {
                ldir[c] = -lf(L[16 + c]);
                len += ldir[c] * ldir[c];
            }
            len = sqrtf(len);
            if (len > 0)
                for (int c = 0; c < 3; c++)
                    ldir[c] /= len;
        } else {                                  /* point, spot */
            float d2 = 0, d, range = lf(L[19]);
            for (int c = 0; c < 3; c++) {
                ldir[c] = lf(L[13 + c]) - p[c];
                d2 += ldir[c] * ldir[c];
            }
            d = sqrtf(d2);
            if (range > 0 && d > range)
                continue;
            if (d > 0)
                for (int c = 0; c < 3; c++)
                    ldir[c] /= d;
            att = lf(L[21]) + lf(L[22]) * d + lf(L[23]) * d2;
            att = att > 0 ? 1.0f / att : 1.0f;
            if (type == 2) {                      /* spot: inner and outer cone */
                float dl = sqrtf(lf(L[16]) * lf(L[16]) + lf(L[17]) * lf(L[17]) + lf(L[18]) * lf(L[18]));
                float rho = 0, ct = cosf(lf(L[24]) * 0.5f), cp = cosf(lf(L[25]) * 0.5f);
                for (int c = 0; c < 3 && dl > 0; c++)
                    rho -= ldir[c] * lf(L[16 + c]) / dl;
                if (rho <= cp)
                    att = 0;
                else if (rho < ct && ct > cp)
                    att *= powf((rho - cp) / (ct - cp), lf(L[20]));
            }
        }
        ndotl = n[0] * ldir[0] + n[1] * ldir[1] + n[2] * ldir[2];
        if (ndotl < 0)
            ndotl = 0;
        for (int c = 0; c < 3; c++)
            out[c] += att * (lf(L[9 + c]) * mat[1][c] + ndotl * lf(L[1 + c]) * mat[0][c]);
    }
    out[3] = mat[0][3];
    return pack_color(out);
}

/* D3DDevice_SetTexture(Stage, pTexture) */
extern void sub_002275E0_gen(void);
void sub_002275E0(void)
{
    WRAP_BEGIN(2);
    sub_002275E0_gen();
    if (a[0] < 4)
        st.tex[a[0]] = a[1];
}

/* D3DDevice_SetStreamSource(StreamNumber, pStreamData, Stride) */
extern void sub_00229A60_gen(void);
void sub_00229A60(void)
{
    WRAP_BEGIN(3);
    sub_00229A60_gen();
    if (a[0] < 16) {
        st.vbs[a[0]] = a[1];
        st.strides[a[0]] = a[2];
    }
    if (a[0] == 0) {
        st.vb = a[1];
        st.stride = a[2];
    }
}

/* ── Vertex shader programs ───────────────────────────────────────────────
 * Programs are captured when created, keyed by handle, and run on the CPU
 * (src/guest/vsh.c). The constant file is the library's own shadow of what
 * it sent the GPU: 4361's SetVertexShaderConstant (0x00229F80) copies each
 * constant to VSH_SHADOW + 16 * slot, slot being the NV2A one (D3D register
 * + 96), unless the device is pure. It is read at each draw. The shadow is
 * the device's +0xB98 (the device is static, at 0x00234C60). */

#define VSH_SHADOW 0x002357F8u

static float vconst[JSF_VSH_CONSTANTS][4];

/* A pure device (D3DCREATE_PUREDEVICE, device flag 0x10) skips the shadow:
 * Orta created one and loaded its bone palettes so, and its skinned
 * programs ran with stale matrices. So the constant setter also writes the
 * shadow here; a pure device never reads it back. */
static void shadow_constants(uint32_t slot, uint32_t src, uint32_t dwords)
{
    if (slot >= JSF_VSH_CONSTANTS || !src)
        return;
    if (dwords > (JSF_VSH_CONSTANTS - slot) * 4)
        dwords = (JSF_VSH_CONSTANTS - slot) * 4;
    for (uint32_t i = 0; i < dwords; i++)
        MEM32(VSH_SHADOW + 16 * slot + 4 * i) = MEM32(src + 4 * i);
}

/* D3DDevice_SetVertexShaderConstant(Register, pConstantData, ConstantCount):
 * Register is D3D's (-96..95). 4361 has this one setter where 4928 had
 * Constant1/4/NotInline. */
extern void sub_00229F80_gen(void);
void sub_00229F80(void)
{
    WRAP_BEGIN(3);
    shadow_constants(a[0] + 96u, a[1], a[2] * 4u);
    sub_00229F80_gen();
}

/* D3DDevice_SetShaderConstantMode(Mode): the 96-constant mode loads its
 * fixed constants (slots 60-62, from a table in the library) straight into
 * the push buffer. */
extern void sub_00229BD0_gen(void);
void sub_00229BD0(void)
{
    if ((MEM32(g_esp + 4) & ~0x10u) == 0)
        shadow_constants(60, 0x002334F0u, 12);
    sub_00229BD0_gen();
}

#define MAX_PROGRAMS 256
static struct { uint32_t handle; jsf_vsh_program *prog; } programs[MAX_PROGRAMS];

/* Declaration-only vertex shaders: CreateVertexShader(pDeclaration, NULL,
 * ...) makes a fixed-function shader whose vertex layout the declaration
 * gives (Jedi Starfighter draws with them; Orta never did). Each is kept
 * as the FVF code with the same layout, and SetVertexShader puts that in
 * st.vshader, so its draws take the fixed-function path. */
#define MAX_DECL_SHADERS 256
#define MAX_DECL_ATTRS   8
typedef struct decl_shader {
    uint32_t handle, fvf;
    bool     gather;            /* attributes not where the FVF has them: copied together per draw */
    uint32_t size;              /* the FVF vertex's bytes */
    int      nattr;
    struct { uint8_t stream; uint16_t src, dst, bytes; } attr[MAX_DECL_ATTRS];
} decl_shader;
static decl_shader decl_shaders[MAX_DECL_SHADERS];
static const decl_shader *cur_decl;     /* the declaration-only shader set, when it must gather */

static bool decl_fvf(uint32_t decl, decl_shader *d);

static const decl_shader *find_decl_shader(uint32_t handle)
{
    for (int i = 0; i < MAX_DECL_SHADERS; i++)
        if (decl_shaders[i].handle == handle && decl_shaders[i].fvf)
            return &decl_shaders[i];
    return NULL;
}

static jsf_vsh_program *find_program(uint32_t handle)
{
    for (int i = 0; i < MAX_PROGRAMS; i++)
        if (programs[i].handle == handle && programs[i].prog)
            return programs[i].prog;
    return NULL;
}

/* D3DDevice_CreateVertexShader(pDeclaration, pFunction, pHandle, Usage) */
extern void sub_00229920_gen(void);
void sub_00229920(void)
{
    WRAP_BEGIN(4);
    uint32_t decl[96], func[1 + 4 * JSF_VSH_MAX_INSNS], nd = 0, nf = 0, handle;
    jsf_vsh_program *p;
    int slot = -1;

    sub_00229920_gen();
    handle = a[2] ? MEM32(a[2]) : 0;
    if (handle && a[0] && !a[1]) {
        decl_shader d;
        uint32_t fvf = decl_fvf(a[0], &d) ? d.fvf : 0;
        int slot = -1;
        for (int i = 0; i < MAX_DECL_SHADERS && slot < 0; i++)
            if (decl_shaders[i].handle == handle || !decl_shaders[i].handle)
                slot = i;
        if (slot >= 0) {
            if (!fvf)
                memset(&d, 0, sizeof d);
            d.handle = handle;
            decl_shaders[slot] = d;
        }
        if (!fvf) {
            char line[256];
            int len = SDL_snprintf(line, sizeof line, "d3d: declaration-only vertex shader 0x%08x not "
                                   "drawn (no FVF like it):", handle);
            for (uint32_t i = 0; i < 12 && len < 230; i++) {
                uint32_t t = MEM32(a[0] + 4 * i);
                len += SDL_snprintf(line + len, sizeof line - len, " %08x", t);
                if (t == 0xFFFFFFFFu)
                    break;
            }
            SDL_Log("%s", line);
        } else {
            SDL_Log("d3d: declaration-only vertex shader 0x%08x drawn as FVF 0x%x%s", handle, fvf,
                    d.gather ? ", its streams copied together" : "");
        }
        return;
    }
    if (!handle || !a[1])
        return;
    for (; a[0] && nd < 96; nd++)
        if ((decl[nd] = MEM32(a[0] + 4 * nd)) == 0xFFFFFFFFu) {
            nd++;
            break;
        }
    func[0] = MEM32(a[1]);
    nf = 1 + 4 * (func[0] >> 16);
    if (nf > SDL_arraysize(func))
        nf = SDL_arraysize(func);
    for (uint32_t i = 1; i < nf; i++)
        func[i] = MEM32(a[1] + 4 * i);

    p = SDL_malloc(sizeof *p);
    if (!p)
        return;
    if (!jsf_vsh_parse(p, func, nf, a[0] ? decl : NULL, nd)) {
        SDL_Log("d3d: vertex shader 0x%08x: function header 0x%08x not handled", handle, func[0]);
        SDL_free(p);
        return;
    }
    for (int i = 0; i < MAX_PROGRAMS && slot < 0; i++)
        if (programs[i].handle == handle)
            slot = i;
    for (int i = 0; i < MAX_PROGRAMS && slot < 0; i++)
        if (!programs[i].prog)
            slot = i;
    if (slot < 0) {
        SDL_Log("d3d: more than %d vertex shaders", MAX_PROGRAMS);
        SDL_free(p);
        return;
    }
    SDL_free(programs[slot].prog);
    programs[slot].handle = handle;
    programs[slot].prog = p;
}

/* D3DDevice_SetPixelShaderConstant(Register, pConstantData, ConstantCount):
 * float4 constants 0-15, routed to a stage's C0/C1 by the definition's
 * PSC0Mapping/PSC1Mapping (a nibble per stage, 0xF = the definition's own
 * PSConstant value). */
static float psconst[16][4];
static bool psconst_set[16];

/* D3DDevice_SetPixelShader(Handle): 0 = fixed-function stages, otherwise
 * the definition at handle + 8 drives the register combiners in ff.frag.
 * Each new one is logged with its definition. */
extern void sub_0022B330_gen(void);
void sub_0022B330(void)
{
    WRAP_BEGIN(1);
    sub_0022B330_gen();
    if (a[0] != st.pshader && a[0]) {
        static uint32_t seen[64];
        static int nseen;
        int i;
        for (i = 0; i < nseen && seen[i] != a[0]; i++)
            ;
        if (i == nseen && nseen < 64) {
            uint32_t def = MEM32(a[0] + 8);
            seen[nseen++] = a[0];
            SDL_Log("d3d: pixel shader 0x%08x set (%d distinct so far), definition:", a[0], nseen);
            for (int r = 0; def && r < 60; r += 10)
                SDL_Log("  ps[%2d] %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x", r,
                        MEM32(def + 4 * r), MEM32(def + 4 * r + 4), MEM32(def + 4 * r + 8),
                        MEM32(def + 4 * r + 12), MEM32(def + 4 * r + 16), MEM32(def + 4 * r + 20),
                        MEM32(def + 4 * r + 24), MEM32(def + 4 * r + 28), MEM32(def + 4 * r + 32),
                        MEM32(def + 4 * r + 36));
        }
    }
    st.pshader = a[0];
    /* The XDK's SetPixelShader loads every constant from the definition
     * into the combiners; values set earlier with SetPixelShaderConstant
     * do not survive it. Kept, a constant meant for another shader replaced
     * the graffiti shader's channel selectors and hid layers of the tag. */
    memset(psconst_set, 0, sizeof psconst_set);
}


extern void sub_0022B500_gen(void);
void sub_0022B500(void)
{
    WRAP_BEGIN(3);
    for (uint32_t i = 0; a[1] && i < a[2]; i++)
        if (a[0] + i < 16) {
            for (int k = 0; k < 4; k++) {
                uint32_t b = MEM32(a[1] + 16 * i + 4 * (uint32_t)k);
                memcpy(&psconst[a[0] + i][k], &b, 4);
            }
            psconst_set[a[0] + i] = true;
        }
    sub_0022B500_gen();
}


/* D3DDevice_SetIndices(pIndexData, BaseVertexIndex) */
extern void sub_002277F0_gen(void);
void sub_002277F0(void)
{
    WRAP_BEGIN(2);
    sub_002277F0_gen();
    st.ib = a[0];
    st.base_vertex = a[1];
}

/* D3DDevice_SetVertexShader(Handle): an FVF code, or a program (bit 0 set). */
extern void sub_00229E20_gen(void);
void sub_00229E20(void)
{
    WRAP_BEGIN(1);
    sub_00229E20_gen();
    st.vshader = a[0];
    cur_decl = NULL;
    if (a[0] & 1) {
        const decl_shader *d = find_decl_shader(a[0]);
        if (d) {
            st.vshader = d->fvf;
            cur_decl = d->gather ? d : NULL;
        }
    }
}

/* D3DDevice_SetTransform(State, pMatrix) */
extern void sub_00226830_gen(void);
void sub_00226830(void)
{
    WRAP_BEGIN(2);
    state_init();
    if (a[0] < TS_COUNT && a[1])
        for (int i = 0; i < 16; i++) {
            uint32_t bits = MEM32(a[1] + 4 * (uint32_t)i);
            memcpy(&st.mat[a[0]][i], &bits, 4);
        }
    sub_00226830_gen();
}

static bool hud_menu(void);
static float hud_anchor(const float b[4], int rtw, int rth);
static bool in_big_piece(const float b[4], float a);
static void target_size(int *w, int *h);
static void mat_mul(const float *a, const float *b, float *out);

/* A depth-only pass: a color target with no memory but a format
 * (NO_COLOR_DATA in the renderer), the shadow map, drawn from the sun
 * through an orthographic projection. The back buffer is all 0. */
static bool depth_only_pass(void)
{
    return !cur_rt.data && cur_rt.format_word;
}

/* Drawing on the screen (the back buffer), not into a texture. */
static bool on_screen(void)
{
    return !cur_rt.data && !cur_rt.format_word;
}

/* A fixed-function draw through an orthographic projection (no w from z)
 * onto the screen: the HUD's way. Not the shadow map's (depth_only_pass):
 * taken for the HUD, the buildings drawn into it were squeezed or put
 * against a side by where they were on the screen, and their shadows
 * flickered in widescreen. */
static bool hud_ortho(void)
{
    const float *m = st.mat[TS_PROJECTION];
    return on_screen() && m[11] == 0.0f && m[15] != 0.0f && !(st.vshader & 1);
}



/* Widescreen: a 3D draw into a viewport smaller than the screen it draws
 * on (the target display's ship, inside its round HUD frame) is part of
 * the HUD. Its viewport is narrowed and moved as the 2D around it is
 * (hud_anchor), and its view is not widened: so the model keeps its shape
 * and stays inside its frame. True, with the viewport to draw at, when
 * this draw is one. */
static bool hud_viewport(float vp[4])
{
    int rtw, rth;
    float b[4], k, at;

    if (!jsf_widescreen_active() || !st.have_viewport || !on_screen())
        return false;
    target_size(&rtw, &rth);
    if ((float)st.vp_w >= 0.9f * (float)rtw && (float)st.vp_h >= 0.9f * (float)rth)
        return false;
    b[0] = (float)st.vp_x; b[1] = (float)st.vp_y;
    b[2] = b[0] + (float)st.vp_w; b[3] = b[1] + (float)st.vp_h;
    k = jsf_widescreen_k();
    /* Inside a panel (drawn before it this frame), that panel's side: a
     * target over the right panel took the target display's viewport for
     * its marker's, and the ship left the panel for the middle. */
    {
        float a = in_big_piece(b, -1.0f) ? -1.0f : in_big_piece(b, 1.0f) ? 1.0f : hud_anchor(b, rtw, rth);
        at = (a + 1.0f) * 0.5f * (float)rtw;
    }
    vp[0] = at + (b[0] - at) * k;
    vp[1] = b[1];
    vp[2] = (float)st.vp_w * k;
    vp[3] = (float)st.vp_h;
    return true;
}

/* Where a fixed-function draw's object origin lands on the screen, in the
 * game's pixels, through the raw projection; false behind the camera. */
static bool origin_pixel(float px[2])
{
    float wv[16], c[4];
    const float *p = st.mat[TS_PROJECTION];
    int rtw, rth;

    mat_mul(st.mat[TS_WORLD], st.mat[TS_VIEW], wv);
    for (int k = 0; k < 4; k++)
        c[k] = wv[12] * p[k] + wv[13] * p[4 + k] + wv[14] * p[8 + k] + wv[15] * p[12 + k];
    if (c[3] <= 0.0f)
        return false;
    target_size(&rtw, &rth);
    px[0] = (c[0] / c[3] + 1.0f) * 0.5f * (float)rtw;
    px[1] = (1.0f - c[1] / c[3]) * 0.5f * (float)rth;
    return true;
}

/* How the current draw's clip-space x is made wide: x' = k x + a (1 - k) w.
 * k narrows the 4:3 view (so the view is wider); a is the point it is
 * narrowed toward, in normalized x (-1 the left edge, 1 the right). The
 * scene: a = 0. A 3D piece of the HUD drawn through an off-center
 * projection over the whole screen (a perspective one whose axis is not
 * the screen's middle: the camera's shift is m[8], m[9]) goes where the
 * 2D around it goes (hud_anchor). In a HUD viewport (hud_viewport) the
 * viewport is moved instead: k = 1. */
static void view_widen(float *k, float *a)
{
    const float *m = st.mat[TS_PROJECTION];
    float vp[4];

    *k = jsf_widescreen_k();
    *a = 0.0f;
    /* A depth-only pass (a color target with no memory, NO_COLOR_DATA in
     * the renderer): the shadow map, drawn from the sun. Not a view of the
     * screen: narrowed, it no longer matched where the game looks it up,
     * and the buildings' shadows came and went as the camera moved (fine
     * at 4:3). Color targets are narrowed: a cutscene's scene is drawn to
     * a texture, then over the screen. */
    if (depth_only_pass()) {
        *k = 1.0f;
        return;
    }
    if (*k == 1.0f || hud_viewport(vp)) {
        *k = 1.0f;
        return;
    }
    if (m[11] != 0.0f && m[15] == 0.0f && fabsf(m[8] / m[11]) > 0.05f) {
        int rtw, rth;
        float cx, cy, b[4];
        target_size(&rtw, &rth);
        cx = (m[8] / m[11] + 1.0f) * 0.5f * (float)rtw;
        cy = (1.0f - m[9] / m[11]) * 0.5f * (float)rth;
        b[0] = cx - 4.0f; b[2] = cx + 4.0f;
        b[1] = cy - 4.0f; b[3] = cy + 4.0f;
        *a = hud_anchor(b, rtw, rth);
    }
}

/* The projection the draws use: the game's, with a perspective one's x
 * scale narrowed for widescreen (src/guest/widescreen.c), so the view is
 * wider. Row vectors: x is column 0. An orthographic one (no w from z) is
 * left alone. */
static const float *projection(void)
{
    static float m[16];
    float k, a;

    view_widen(&k, &a);
    if (k != 1.0f && nhud_boxes && on_screen() && st.mat[TS_PROJECTION][11] != 0.0f) {
        float px[2];
        if (origin_pixel(px))
            for (int i = nhud_boxes - 1; i >= 0; i--)
                if (px[0] >= hud_boxes[i].b[0] && px[0] <= hud_boxes[i].b[2] &&
                    px[1] >= hud_boxes[i].b[1] && px[1] <= hud_boxes[i].b[3]) {
                    a = hud_boxes[i].anchor;     /* narrowed toward where its frame went */
                    break;
                }
    }
    if (k == 1.0f || st.mat[TS_PROJECTION][11] == 0.0f)
        return st.mat[TS_PROJECTION];
    memcpy(m, st.mat[TS_PROJECTION], sizeof m);
    for (int r = 0; r < 4; r++)
        m[r * 4] = k * m[r * 4] + a * (1.0f - k) * m[r * 4 + 3];
    return m;
}

/* D3DDevice_SetViewport(pViewport): D3DVIEWPORT8 {X, Y, Width, Height,
 * float MinZ, float MaxZ}. */
extern void sub_00227170_gen(void);
void sub_00227170(void)
{
    WRAP_BEGIN(1);
    if (a[0]) {
        uint32_t z0 = MEM32(a[0] + 16), z1 = MEM32(a[0] + 20);
        st.vp_x = MEM32(a[0]);
        st.vp_y = MEM32(a[0] + 4);
        st.vp_w = MEM32(a[0] + 8);
        st.vp_h = MEM32(a[0] + 12);
        memcpy(&st.vp_minz, &z0, 4);
        memcpy(&st.vp_maxz, &z1, 4);
        st.have_viewport = true;
    }
    sub_00227170_gen();
}

/* ── Draws ────────────────────────────────────────────────────────────── */

static void mat_mul(const float *a, const float *b, float *out)
{
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            float v = 0;
            for (int k = 0; k < 4; k++)
                v += a[r * 4 + k] * b[k * 4 + c];
            out[r * 4 + c] = v;
        }
}

static float f32(uint32_t va)
{
    uint32_t bits = MEM32(va);
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

static void unpack_d3dcolor(uint32_t c, float out[4])
{
    out[0] = (float)((c >> 16) & 0xFF) / 255.0f;
    out[1] = (float)((c >> 8) & 0xFF) / 255.0f;
    out[2] = (float)(c & 0xFF) / 255.0f;
    out[3] = (float)(c >> 24) / 255.0f;
}

/* Movies: the game draws each picture as one screen-space quad from its
 * movie player (the draw returning to 0x000688E3) with the decoded frames
 * as its texture, the picture at the texture's top left (the opening:
 * 640 x 480 placed 56 lines down, the picture its top 360 lines, so the
 * frame has black bars). The picture's size is the .sfd's own: its MPEG
 * sequence header, read when the movie setup opens it (jsf_movie_opened);
 * a height padded to 16 lines for the encoder (640 x 368 for 640 x 360)
 * taken back to its 16:9 or 4:3 height. The picture's rectangle on screen
 * goes through the quad's texture coordinates. */
static int movie_w, movie_h;    /* the movie's picture, pixels; 0: not known */

/* The picture size in an .sfd's MPEG sequence header (in its first 64 KB);
 * false if the file is not there or has none. */
static bool sfd_picture(const char *path, int *pw, int *ph)
{
    static uint8_t buf[65536];
    SDL_IOStream *io = SDL_IOFromFile(path, "rb");
    size_t got;

    if (!io)
        return false;
    got = SDL_ReadIO(io, buf, sizeof buf);
    SDL_CloseIO(io);
    for (size_t p = 0; p + 7 < got; p++)
        if (buf[p] == 0 && buf[p + 1] == 0 && buf[p + 2] == 1 && buf[p + 3] == 0xB3) {
            int w = buf[p + 4] << 4 | buf[p + 5] >> 4, h = (buf[p + 5] & 15) << 8 | buf[p + 6];
            int h169 = w * 9 / 16, h43 = w * 3 / 4;
            if (h % 16 == 0 && h169 < h && h - h169 < 16)
                h = h169;
            else if (h % 16 == 0 && h43 < h && h - h43 < 16)
                h = h43;
            *pw = w;
            *ph = h;
            return w > 0 && h > 0;
        }
    return false;
}

void jsf_movie_opened(uint32_t name_va)
{
    char name[128], path[JSF_PATH_MAX];
    const char *base = name, *rel = name, *dir = jsf_guest_game_dir();
    static const char *movie_dirs[] = { "Movie", "movie", "MOVIE" };
    size_t n = 0;
    bool ok;

    movie_w = movie_h = 0;
    while (n + 1 < sizeof name && MEM8(name_va + n))
        name[n] = (char)MEM8(name_va + n), n++;
    name[n] = 0;
    for (const char *c = name; *c; c++)
        if (*c == '\\' || *c == '/' || *c == ':')
            base = c + 1;
    /* The name as the game gives it, if it has a folder; */
    if (SDL_strncasecmp(rel, "\\Device\\CdRom0\\", 15) == 0)
        rel += 15;
    else if (rel[0] && rel[1] == ':')
        rel += rel[2] == '\\' || rel[2] == '/' ? 3 : 2;
    snprintf(path, sizeof path, "%s/%s", dir, rel);
    for (char *c = path + strlen(dir); *c; c++)
        if (*c == '\\')
            *c = '/';
    ok = sfd_picture(path, &movie_w, &movie_h);
    /* else Movie/ (the game's own films); */
    for (size_t k = 0; !ok && k < SDL_arraysize(movie_dirs); k++) {
        snprintf(path, sizeof path, "%s/%s/%s", dir, movie_dirs[k], base);
        ok = sfd_picture(path, &movie_w, &movie_h);
    }
    /* else any folder one down (P1Media: the original game's films). */
    if (!ok) {
        char pattern[160];
        int count = 0;
        char **hits;
        snprintf(pattern, sizeof pattern, "*/%s", base);
        hits = SDL_GlobDirectory(dir, pattern, SDL_GLOB_CASEINSENSITIVE, &count);
        if (hits && count > 0) {
            snprintf(path, sizeof path, "%s/%s", dir, hits[0]);
            ok = sfd_picture(path, &movie_w, &movie_h);
        }
        SDL_free(hits);
    }
    if (!ok)
        movie_w = movie_h = 0;
    SDL_Log("d3d: movie %s: picture %dx%d", name, movie_w, movie_h);
}

static void mark_movie(uint32_t fvf, uint32_t base, uint32_t stride, uint32_t first, uint32_t count)
{
    /* XYZRHW, then diffuse and specular if present, then texture 0's u, v */
    uint32_t uv = 16 + (fvf & 0x040 ? 4u : 0u) + (fvf & 0x080 ? 4u : 0u);
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f, u0 = 1e9f, v0 = 1e9f, u1 = -1e9f, v1 = -1e9f;

    for (uint32_t i = 0; i < count; i++) {
        uint32_t at = base + (first + i) * stride, w[4];
        float f[4];
        w[0] = MEM32(at);
        w[1] = MEM32(at + 4);
        w[2] = MEM32(at + uv);
        w[3] = MEM32(at + uv + 4);
        memcpy(f, w, sizeof f);
        x0 = SDL_min(x0, f[0]); x1 = SDL_max(x1, f[0]);
        y0 = SDL_min(y0, f[1]); y1 = SDL_max(y1, f[1]);
        u0 = SDL_min(u0, f[2]); u1 = SDL_max(u1, f[2]);
        v0 = SDL_min(v0, f[3]); v1 = SDL_max(v1, f[3]);
    }
    x0 += 0.5f;     /* the quad's half-pixel offset */
    x1 += 0.5f;
    y0 += 0.5f;
    y1 += 0.5f;
    if (movie_w > 0 && (fvf >> 8 & 15) >= 1 && u1 - u0 > 1.0f && v1 - v0 > 1.0f) {
        /* texel coordinates (a linear texture): the picture is texels
         * 0..w, 0..h */
        float sx = (x1 - x0) / (u1 - u0), sy = (y1 - y0) / (v1 - v0);
        float px0 = x0 + (0.0f - u0) * sx, py0 = y0 + (0.0f - v0) * sy;
        jsf_gfx_mark_movie(px0, py0, px0 + (float)movie_w * sx, py0 + (float)movie_h * sy);
    } else    /* not known: the opening's shape, 16:9 from the quad's top */
        jsf_gfx_mark_movie(x0, y0, x1, y0 + (x1 - x0) * 9.0f / 16.0f);
}

static void fill_draw_state(jsf_draw *d, bool pretransformed)
{
    int rtw, rth;

    memset(d, 0, sizeof *d);
    target_size(&rtw, &rth);
    {   /* who drew it (captures): the D3D call's return, then up the ebp chain */
        uint32_t bp = g_ebp;
        d->caller[0] = MEM32(g_esp);
        for (int k = 1; k < 3; k++) {
            if (bp < 0x00010000u || bp >= 0x04000000u || (bp & 3))
                break;
            d->caller[k] = MEM32(bp + 4);
            bp = MEM32(bp);
        }
    }
    d->vertex_info[0] = st.vshader;
    d->vertex_info[1] = RS(RS_LIGHTING);
    {
        uint32_t lights[8];
        d->vertex_info[2] = (RS(RS_COLORVERTEX) & 0xFF) | (uint32_t)enabled_lights(lights) << 8;
    }
    d->vertex_info[3] = (RS(RS_DIFFUSEMATERIALSOURCE) & 0xF) << 12 | (RS(RS_AMBIENTMATERIALSOURCE) & 0xF) << 8 |
                        (RS(RS_SPECULARMATERIALSOURCE) & 0xF) << 4 | (RS(RS_EMISSIVEMATERIALSOURCE) & 0xF);
    d->vertex_info[4] = RS(RS_AMBIENT);
    d->vertex_info[5] = pack_color(st.material[0]);
    d->vertex_info[6] = pack_color(st.material[1]);
    d->vertex_info[7] = pack_color(st.material[3]);
    d->ps.blend_enable = RS(RS_ALPHABLENDENABLE) != 0;
    d->ps.src_blend = (uint16_t)RS(RS_SRCBLEND);
    d->ps.dst_blend = (uint16_t)RS(RS_DESTBLEND);
    d->ps.blend_op = (uint16_t)RS(RS_BLENDOP);
    d->ps.z_enable = RS(RS_ZENABLE) != 0;
    d->ps.z_write = RS(RS_ZWRITEENABLE) != 0;
    d->ps.z_func = (uint16_t)RS(RS_ZFUNC);
    d->ps.color_write = RS(RS_COLORWRITEENABLE);
    /* D3DCULL_NONE 0, D3DCULL_CW 0x900, D3DCULL_CCW 0x901 (GL-valued). */
    d->ps.cull = RS(RS_CULLMODE) == 0x900 ? 1 : RS(RS_CULLMODE) == 0x901 ? 2 : 0;
    /* Stencil (STENCILENABLE 144 and STENCILFAIL 145: their setters write
     * there; the rest sit with the simple states). */
    if (RS(RS_STENCILENABLE)) {
        d->ps.stencil_enable = 1;
        d->ps.stencil_func = (uint16_t)RS(RS_STENCILFUNC);
        d->ps.stencil_fail = (uint16_t)RS(RS_STENCILFAIL);
        d->ps.stencil_zfail = (uint16_t)RS(RS_STENCILZFAIL);
        d->ps.stencil_pass = (uint16_t)RS(RS_STENCILPASS);
        d->ps.stencil_mask = (uint8_t)RS(RS_STENCILMASK);
        d->ps.stencil_write_mask = (uint8_t)RS(RS_STENCILWRITEMASK);
        d->stencil_ref = (uint8_t)RS(RS_STENCILREF);
    }
    /* Polygon offset, as D3DRS_ZBIAS leaves it: offset -ZBias depth units,
     * slope scale -ZBias times a constant. Our depth is 24-bit; a 16-bit
     * depth surface's unit (Orta's shadow map, LIN_D16) is 256 of ours, and
     * left unscaled the shadow pass's offset was too small to keep a lit
     * surface from shadowing itself. */
    if (depth_only_pass()) {
        /* The shadow pass's depth settings, each time they change (at most
         * 12 lines): what keeps a lit face from shadowing itself */
        static uint32_t last[7];
        static int logged;
        uint32_t now[7] = { RS(RS_SOLIDOFFSETENABLE), RS(RS_POLYGONOFFSETZOFFSET), RS(RS_POLYGONOFFSETZSLOPESCALE),
                            RS(130), RS(RS_CULLMODE), RS(RS_ZFUNC), cur_zformat };
        if (memcmp(now, last, sizeof now) != 0 && logged < 12) {
            float o, sl;
            memcpy(&o, &now[1], 4);
            memcpy(&sl, &now[2], 4);
            memcpy(last, now, sizeof now);
            logged++;
            SDL_Log("d3d: shadow pass: solid offset %u (offset %g, slope %g), ZBias %u, cull %x, zfunc %x, "
                    "depth format 0x%02x", now[0], o, sl, now[3], now[4], now[5], now[6]);
        }
    }
    if (RS(RS_SOLIDOFFSETENABLE)) {
        uint32_t o = RS(RS_POLYGONOFFSETZOFFSET), sl = RS(RS_POLYGONOFFSETZSLOPESCALE);
        memcpy(&d->ps.depth_bias, &o, 4);
        memcpy(&d->ps.depth_slope, &sl, 4);
        if (cur_zformat == 0x2C || cur_zformat == 0x2D || cur_zformat == 0x30 || cur_zformat == 0x31)
            d->ps.depth_bias *= 256.0f;
        /* The slope part is in pixels of the target: a shadow map drawn at
         * the render scale has that many more of them each way, and the
         * same slope over a pixel a scale's part as deep. Unscaled, the
         * bias was a quarter of the game's at 4x, and the buildings' faces
         * toward the sun shadowed themselves in a pattern that moved with
         * the camera (Jedi Starfighter: offset 2, slope 3, D16). */
        if (depth_only_pass())
            d->ps.depth_slope *= jsf_gfx_shadow_scale();
    }

    for (int s = 0; s < 4; s++) {
        uint32_t t = st.tex[s];
        d->ff.color_op[s][0] = (int32_t)TS(s, TSS_COLOROP);
        d->ff.color_op[s][1] = (int32_t)TS(s, TSS_COLORARG1);
        d->ff.color_op[s][2] = (int32_t)TS(s, TSS_COLORARG2);
        d->ff.color_op[s][3] = (int32_t)TS(s, TSS_COLORARG0);
        d->ff.alpha_op[s][0] = (int32_t)TS(s, TSS_ALPHAOP);
        d->ff.alpha_op[s][1] = (int32_t)TS(s, TSS_ALPHAARG1);
        d->ff.alpha_op[s][2] = (int32_t)TS(s, TSS_ALPHAARG2);
        d->ff.alpha_op[s][3] = (int32_t)TS(s, TSS_ALPHAARG0);
        d->ff.stage_misc[s][0] = (int32_t)TS(s, TSS_RESULTARG);
        d->ff.stage_misc[s][1] = t != 0;
        d->ff.stage_misc[s][2] = s;
        d->ff.tc_scale[s][0] = d->ff.tc_scale[s][1] = 1.0f;
        /* BUMPENVMAT00, 01, 11, 10, LSCALE, LOFFSET: indices 22-27, which
         * 0x002B0260 copies as they are into the NV2A's per-stage bump
         * environment methods (0x1B68). */
        for (int i = 0; i < 4; i++) {
            uint32_t m = TS(s, TSS_BUMPENVMAT00 + i);
            memcpy(&d->ff.bump_mat[s][i], &m, 4);
        }
        for (int i = 0; i < 2; i++) {
            uint32_t m = TS(s, TSS_BUMPENVMAT00 + 4 + i);
            memcpy(&d->ff.bump_lum[s][i], &m, 4);
        }
        if (t) {
            jsf_xtex_info ti;
            jsf_xtex_describe(MEM32(t + 12), MEM32(t + 16), &ti);
            if (ti.pitch && ti.width && ti.height) {    /* linear: texel coordinates */
                d->ff.tc_scale[s][0] = 1.0f / (float)ti.width;
                d->ff.tc_scale[s][1] = 1.0f / (float)ti.height;
            }
            /* No alpha in the format: alpha reads as 1. Decoded textures
             * have it already; render targets (RGBA on our side) need it. */
            switch (ti.format) {
            case 0x03: case 0x05: case 0x07: case 0x11: case 0x1C: case 0x1E:
                d->ff.tc_scale[s][2] = 1.0f;
                break;
            case 0x28:      /* V8U8 */
                d->ff.tc_scale[s][3] = 1.0f;
                break;
            case 0x2A: case 0x2B: case 0x2E: case 0x2F:     /* D24S8, F24S8 */
            case 0x2C: case 0x2D: case 0x30: case 0x31:     /* D16, F16 */
                /* A shadow map: the texel is the comparison of r/q with the
                 * stored depth, by SHADOWFUNC (a D3DCMP_*: NEVER 0x200 up to
                 * ALWAYS 0x207), r/q in the format's depth units. */
                d->ff.stage_misc[s][3] = 8 | (int32_t)((RS(RS_SHADOWFUNC) - 0x200) & 7)
                    | (ti.format == 0x2C || ti.format == 0x2D || ti.format >= 0x30 ? 0 : 16)
                    | (jsf_gfx_depth_reversed() ? 32 : 0);      /* stored as 1 - z (renderer.c) */
                {
                    /* each function once: the game alternates between them */
                    static uint8_t logged_funcs;
                    uint32_t logged_func = RS(RS_SHADOWFUNC);
                    if (logged_func - 0x200u < 8u && !(logged_funcs & (1u << (logged_func - 0x200u)))) {
                        logged_funcs |= (uint8_t)(1u << (logged_func - 0x200u));
                        logged_func = RS(RS_SHADOWFUNC);
                        SDL_Log("d3d: shadow map at 0x%08x (format 0x%02x) compared with SHADOWFUNC 0x%x",
                                MEM32(t + 4), ti.format, logged_func);
                    }
                }
                break;
            }
            d->tex[s].data = MEM32(t + 4);
            d->tex[s].format_word = MEM32(t + 12);
            d->tex[s].size_word = MEM32(t + 16);
            d->tex[s].address_u = (uint8_t)TS(s, TSS_ADDRESSU);
            d->tex[s].address_v = (uint8_t)TS(s, TSS_ADDRESSV);
            d->tex[s].mag_filter = (uint8_t)TS(s, TSS_MAGFILTER);
            d->tex[s].min_filter = (uint8_t)TS(s, TSS_MINFILTER);
            d->tex[s].mip_filter = (uint8_t)TS(s, TSS_MIPFILTER);
        }
    }
    {
        uint32_t tf = RS(RS_TEXTUREFACTOR);
        d->ff.tfactor[0] = (float)((tf >> 16) & 0xFF) / 255.0f;
        d->ff.tfactor[1] = (float)((tf >> 8) & 0xFF) / 255.0f;
        d->ff.tfactor[2] = (float)(tf & 0xFF) / 255.0f;
        d->ff.tfactor[3] = (float)(tf >> 24) / 255.0f;
    }
    if (st.pshader) {
        /* D3DPIXELSHADERDEF, at handle + 8 (4134 and 4928 alike), in words:
         * 0 PSAlphaInputs[8], 8 FinalCombinerInputsABCD, 9 ...EFG,
         * 10 PSConstant0[8], 18 PSConstant1[8], 26 PSAlphaOutputs[8],
         * 34 PSRGBInputs[8], 42 CompareMode, 43/44 FinalCombinerConstant0/1,
         * 45 PSRGBOutputs[8], 53 PSCombinerCount, 54 PSTextureModes,
         * 57/58 PSC0Mapping/PSC1Mapping, 59 PSFinalCombinerConstants. */
        uint32_t def = MEM32(st.pshader + 8);
        if (def) {
            for (int i = 0; i < 8; i++) {
                d->ff.ps_a_in[i] = (int32_t)MEM32(def + 4 * (0 + i));
                d->ff.ps_a_out[i] = (int32_t)MEM32(def + 4 * (26 + i));
                d->ff.ps_rgb_in[i] = (int32_t)MEM32(def + 4 * (34 + i));
                d->ff.ps_rgb_out[i] = (int32_t)MEM32(def + 4 * (45 + i));
                unpack_d3dcolor(MEM32(def + 4 * (10 + i)), d->ff.ps_c0[i]);
                unpack_d3dcolor(MEM32(def + 4 * (18 + i)), d->ff.ps_c1[i]);
            }
            {   /* Constants routed from SetPixelShaderConstant. */
                uint32_t m0 = MEM32(def + 4 * 57), m1 = MEM32(def + 4 * 58);
                for (int i = 0; i < 8; i++) {
                    uint32_t k0 = (m0 >> (4 * i)) & 0xF, k1 = (m1 >> (4 * i)) & 0xF;
                    if (k0 < 0xF && psconst_set[k0])
                        memcpy(d->ff.ps_c0[i], psconst[k0], sizeof psconst[k0]);
                    if (k1 < 0xF && psconst_set[k1])
                        memcpy(d->ff.ps_c1[i], psconst[k1], sizeof psconst[k1]);
                }
            }
            d->ff.ps_final[0] = (int32_t)MEM32(def + 4 * 8);
            d->ff.ps_final[1] = (int32_t)MEM32(def + 4 * 9);
            d->ff.ps_final[2] = (int32_t)MEM32(def + 4 * 53);
            d->ff.ps_final[3] = (int32_t)MEM32(def + 4 * 54);
            unpack_d3dcolor(MEM32(def + 4 * 43), d->ff.ps_fc0);
            unpack_d3dcolor(MEM32(def + 4 * 44), d->ff.ps_fc1);
            {   /* 59 PSFinalCombinerConstants: which SetPixelShaderConstant
                 * register feeds the final combiner's C0 (bits 0-3) and C1
                 * (bits 4-7); 0xF for none. */
                uint32_t fm = MEM32(def + 4 * 59), k0 = fm & 0xF, k1 = (fm >> 4) & 0xF;
                if (k0 < 0xF && psconst_set[k0])
                    memcpy(d->ff.ps_fc0, psconst[k0], sizeof psconst[k0]);
                if (k1 < 0xF && psconst_set[k1])
                    memcpy(d->ff.ps_fc1, psconst[k1], sizeof psconst[k1]);
            }
        }
    }
    /* Fog (FOGCOLOR is state 119 in 4361: its setter writes there). */
    if (RS(RS_FOGENABLE)) {
        uint32_t v;
        d->ff.fog_mode[0] = 1;
        d->ff.fog_mode[1] = pretransformed ? 0 : (int32_t)RS(RS_FOGTABLEMODE);
        unpack_d3dcolor(RS(RS_FOGCOLOR), d->ff.fog_color);
        v = RS(RS_FOGSTART);   memcpy(&d->ff.fog_params[0], &v, 4);
        v = RS(RS_FOGEND);     memcpy(&d->ff.fog_params[1], &v, 4);
        v = RS(RS_FOGDENSITY); memcpy(&d->ff.fog_params[2], &v, 4);
    }
    d->ff.alpha_test[0] = RS(RS_ALPHATESTENABLE) != 0;
    d->ff.alpha_test[1] = (int32_t)RS(RS_ALPHAFUNC);
    d->ff.alpha_test[2] = (int32_t)(RS(RS_ALPHAREF) & 0xFF);
    d->ff.alpha_test[3] = RS(RS_SPECULARENABLE) != 0;

    if (pretransformed || !st.have_viewport) {
        d->viewport[2] = (float)rtw;
        d->viewport[3] = (float)rth;
        d->viewport[5] = 1.0f;
    } else {
        float hv[4];
        d->viewport[0] = (float)st.vp_x;
        d->viewport[1] = (float)st.vp_y;
        d->viewport[2] = (float)st.vp_w;
        d->viewport[3] = (float)st.vp_h;
        d->viewport[4] = st.vp_minz;
        d->viewport[5] = st.vp_maxz;
        if (hud_viewport(hv))
            memcpy(d->viewport, hv, sizeof hv);
    }
}

/* D3DTSS_TEXTURETRANSFORMFLAGS: stage s's coordinates times its texture
 * matrix (D3DTS_TEXTURE0 + s), as a row vector. Low byte: how many output
 * components the rasterizer uses (0 disables); 256 (PROJECTED): divide by
 * the last of them. The input is padded the way D3D pads it: the first
 * missing component is 1, so a 2D coordinate (u, v, 1, 0) picks up the
 * matrix's third row as a translation -- how textures are scrolled. */
static void texture_transform(int s, uint32_t n, float *tc)
{
    uint32_t flags = TS(s, TSS_TEXTURETRANSFORMFLAGS), count = flags & 0xFF;
    const float *m = st.mat[TS_TEXTURE0 + s];
    float in[4] = { 0, 0, 0, 0 }, out[4];

    if (!count)
        return;
    for (uint32_t c = 0; c < n && c < 4; c++)
        in[c] = tc[c];
    if (n < 4)
        in[n] = 1.0f;
    for (int c = 0; c < 4; c++)
        out[c] = in[0] * m[c] + in[1] * m[4 + c] + in[2] * m[8 + c] + in[3] * m[12 + c];
    if ((flags & 256) && count >= 2 && count <= 4 && out[count - 1] != 0.0f)
        for (uint32_t c = 0; c + 1 < count; c++)
            out[c] /= out[count - 1];
    for (int c = 0; c < 4; c++)
        tc[c] = out[c];
    /* q for the rasterizer's divide: only a fourth output component that
     * was not divided here. */
    if (count != 4 || (flags & 256))
        tc[3] = 0.0f;
}

/* D3D point size in pixels: the vertex's own (FVF PSIZE) or POINTSIZE; with
 * POINTSCALEENABLE, scaled by distance d from the eye as
 * Vh * size * sqrt(1 / (A + B d + C d^2)); then clamped to MIN..MAX. */
static float point_size(float size, float d, bool scale)
{
    float mn = lf(RS(RS_POINTSIZE_MIN)), mx = lf(RS(RS_POINTSIZE_MAX));

    if (scale) {
        float a = lf(RS(RS_POINTSCALE_A)), b = lf(RS(RS_POINTSCALE_A + 1)), c = lf(RS(RS_POINTSCALE_A + 2));
        float q = a + b * d + c * d * d;
        size = q > 0.0f ? (float)st.vp_h * size * sqrtf(1.0f / q) : 0.0f;
    }
    if (size < mn) size = mn;
    if (mx > 0.0f && size > mx) size = mx;
    return size;
}

/* Where an FVF puts each element in a vertex. */
typedef struct fvf_layout {
    bool     pre, has_diffuse, has_specular, has_normal;
    uint32_t normal_off, psize_off, diffuse_off, specular_off, size;
    uint32_t ntc, tc_off[4], tc_n[4];
} fvf_layout;

static bool layout_fvf(uint32_t fvf, fvf_layout *l)
{
    uint32_t pos = fvf & 0x00E, off;

    memset(l, 0, sizeof *l);
    l->pre = pos == 0x004;
    l->has_diffuse = (fvf & 0x40) != 0;
    l->has_specular = (fvf & 0x80) != 0;
    l->has_normal = (fvf & 0x10) != 0;
    l->ntc = (fvf >> 8) & 0xF;
    if (pos == 0x002) off = 12;
    else if (pos == 0x004) off = 16;
    else if (pos >= 0x006 && pos <= 0x00C) off = 12 + 4 * ((pos - 0x004) / 2);
    else return false;
    if (fvf & 0x010) { l->normal_off = off; off += 12; }   /* normal */
    if (fvf & 0x020) { l->psize_off = off; off += 4; }     /* point size */
    if (l->has_diffuse) { l->diffuse_off = off; off += 4; }
    if (l->has_specular) { l->specular_off = off; off += 4; }
    for (uint32_t i = 0; i < l->ntc && i < 4; i++) {
        static const uint32_t sizes[4] = { 2, 3, 4, 1 };
        l->tc_n[i] = sizes[(fvf >> (16 + 2 * i)) & 3];
        l->tc_off[i] = off;
        off += 4 * l->tc_n[i];
    }
    l->size = off;
    return true;
}

/* The FVF a declaration's registers make, and where each attribute comes
 * from. Registers FVF has: position 0 (FLOAT3, or FLOAT4 pretransformed),
 * normal 2 (FLOAT3), diffuse 3 and specular 4 (D3DCOLOR), texture
 * coordinates 9.. (FLOAT1-4, from 9 on without gaps); in any streams, any
 * order. When they are all in stream 0 where the FVF puts them, the draw
 * reads the stream as it is; otherwise (Jedi Starfighter keeps each in a
 * stream of its own) each draw copies them together (gather_decl).
 * False for anything else. */
static bool decl_fvf(uint32_t decl, decl_shader *d)
{
    uint32_t offset[16] = { 0 }, stream = 0, fvf = 0, ntc = 0;
    int have_tc[4] = { -1, -1, -1, -1 }, src_of[16];
    struct { uint8_t stream; uint16_t src, bytes; } at[16];
    fvf_layout l;

    for (int r = 0; r < 16; r++)
        src_of[r] = -1;
    for (uint32_t i = 0; i < 64; i++) {
        uint32_t t = MEM32(decl + 4 * i), kind = t >> 29;
        if (t == 0xFFFFFFFFu)                    /* D3DVSD_END */
            break;
        if (kind == 1) {                         /* D3DVSD_STREAM(n) */
            stream = t & 0xF;
        } else if (kind == 2) {
            uint32_t reg = t & 0x1F, type = (t >> 16) & 0xFF, bytes;
            if (t & 0x10000000u) {               /* SKIP: dwords, or bytes */
                uint32_t n = (t >> 16) & 0xFF;
                offset[stream] += (t & 0x08000000u) ? n : 4u * n;
                continue;
            }
            if (reg == 0 && (type == 0x32 || type == 0x42))
                fvf |= type == 0x32 ? 0x002u : 0x004u;
            else if (reg == 2 && type == 0x32)
                fvf |= 0x010u;
            else if (reg == 3 && type == 0x40)
                fvf |= 0x040u;
            else if (reg == 4 && type == 0x40)
                fvf |= 0x080u;
            else if (reg >= 9 && reg <= 12 && (type & 0x0F) == 0x2 && (type >> 4) >= 1 && (type >> 4) <= 4)
                have_tc[reg - 9] = (int)(type >> 4);
            else
                return false;
            if (src_of[reg] >= 0)
                return false;
            bytes = jsf_vsh_type_size((uint8_t)type);
            src_of[reg] = (int)reg;
            at[reg].stream = (uint8_t)stream;
            at[reg].src = (uint16_t)offset[stream];
            at[reg].bytes = (uint16_t)bytes;
            offset[stream] += bytes;
        } else if (kind != 0) {
            return false;                        /* constants, extensions */
        }
    }
    for (int k = 0; k < 4; k++) {
        static const uint32_t code[5] = { 0, 3, 0, 1, 2 };     /* by float count: FVF size code */
        if (have_tc[k] < 0)
            break;
        fvf |= code[have_tc[k]] << (16 + 2 * k);
        ntc++;
    }
    for (int k = (int)ntc; k < 4; k++)
        if (have_tc[k] >= 0)
            return false;                        /* a gap in the coordinate sets */
    fvf |= ntc << 8;
    if (!(fvf & 0x00E) || !layout_fvf(fvf, &l))
        return false;

    memset(d, 0, sizeof *d);
    d->fvf = fvf;
    d->size = l.size;
    {
        static const int regs[8] = { 0, 2, 3, 4, 9, 10, 11, 12 };
        uint32_t dst[8] = { 0, l.normal_off, l.diffuse_off, l.specular_off,
                            l.tc_off[0], l.tc_off[1], l.tc_off[2], l.tc_off[3] };
        for (int k = 0; k < 8; k++) {
            int r = regs[k];
            if (src_of[r] < 0)
                continue;
            d->attr[d->nattr].stream = at[r].stream;
            d->attr[d->nattr].src = at[r].src;
            d->attr[d->nattr].dst = (uint16_t)dst[k];
            d->attr[d->nattr].bytes = at[r].bytes;
            if (at[r].stream != 0 || at[r].src != dst[k])
                d->gather = true;
            d->nattr++;
        }
    }
    return true;
}

/* D3DTSS_TEXCOORDINDEX: the coordinate set in the low word; the high word
 * asks for generated coordinates instead (D3DTSS_TCI_*): 1 camera-space
 * normal, 2 camera-space position; others are not handled (0). */
static void stage_coords(bool pre, uint32_t set_of[4], uint32_t gen[4])
{
    for (int s = 0; s < 4; s++) {
        set_of[s] = TS(s, TSS_TEXCOORDINDEX) & 0xFFFF;
        gen[s] = pre ? 0 : TS(s, TSS_TEXCOORDINDEX) >> 16;
        if (gen[s] > 2) {
            static uint32_t warned;
            if (!(warned & (1u << (gen[s] & 31)))) {
                warned |= 1u << (gen[s] & 31);
                SDL_Log("d3d: texture coordinate generation 0x%x not handled", gen[s] << 16);
            }
            gen[s] = 0;
        }
    }
}

/* The normal the hardware holds. Each vertex attribute's register keeps
 * the value of the last vertex a draw streamed (the last index, for an
 * indexed draw; xemu does the same), and a draw whose format has no normal
 * is lit with that one (a JSRF map panel, lit FVF 0x102
 * drawn after FVF 0x112 pins, was black with a zero normal). Set by
 * latch_normal after every draw and by SetVertexData*(D3DVSDE_NORMAL). */
static float latched_normal[3];

/* Fetch vertices [first, first + count) of an FVF stream into our layout. */
static bool fetch_fvf(uint32_t fvf, uint32_t base, uint32_t stride, uint32_t first, uint32_t count,
                      jsf_vertex *out, bool *pretransformed)
{
    fvf_layout l;
    uint32_t ntc, *tc_off = l.tc_off, *tc_n = l.tc_n;
    uint32_t diffuse_off, specular_off, normal_off, psize_off, set_of[4], gen[4];
    bool has_diffuse, has_specular, has_normal;
    bool lit, scale;
    uint32_t lights[8];
    int nlights = 0;
    float wvp[16], wv[16];
    int rtw, rth;

    if (!layout_fvf(fvf, &l))
        return false;
    *pretransformed = l.pre;
    ntc = l.ntc;
    diffuse_off = l.diffuse_off; specular_off = l.specular_off;
    normal_off = l.normal_off; psize_off = l.psize_off;
    has_diffuse = l.has_diffuse; has_specular = l.has_specular; has_normal = l.has_normal;
    if (!stride)
        stride = l.size;
    stage_coords(l.pre, set_of, gen);

    target_size(&rtw, &rth);
    lit = !*pretransformed && RS(RS_LIGHTING);
    if (lit)
        nlights = enabled_lights(lights);
    scale = !*pretransformed && RS(RS_POINTSCALEENABLE);
    mat_mul(st.mat[TS_WORLD], st.mat[TS_VIEW], wv);
    mat_mul(wv, projection(), wvp);

    for (uint32_t i = 0; i < count; i++) {
        uint32_t v = base + (first + i) * stride;
        jsf_vertex *o = &out[i];
        float x = f32(v), y = f32(v + 4), z = f32(v + 8);

        memset(o, 0, sizeof *o);
        if (*pretransformed) {
            float rhw = f32(v + 12), w = rhw != 0.0f ? 1.0f / rhw : 1.0f;
            o->pos[0] = (x / (float)rtw * 2.0f - 1.0f) * w;
            o->pos[1] = (1.0f - y / (float)rth * 2.0f) * w;
            o->pos[2] = z * w;
            o->pos[3] = w;
        } else {
            for (int c = 0; c < 4; c++)
                o->pos[c] = x * wvp[c] + y * wvp[4 + c] + z * wvp[8 + c] + wvp[12 + c];
        }
        o->diffuse = has_diffuse ? MEM32(v + diffuse_off) : 0xFFFFFFFFu;
        o->specular = has_specular ? MEM32(v + specular_off) : 0;
        {
            float e[3] = { 0, 0, 0 };
            if (scale)
                for (int c = 0; c < 3; c++)
                    e[c] = x * wv[c] + y * wv[4 + c] + z * wv[8 + c] + wv[12 + c];
            o->psize = point_size(fvf & 0x020 ? f32(v + psize_off) : lf(RS(RS_POINTSIZE)),
                                  sqrtf(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]), scale);
        }
        if (lit) {
            const float *w = st.mat[TS_WORLD];
            float wp[3], wn[3] = { 0, 0, 0 };
            for (int c = 0; c < 3; c++)
                wp[c] = x * w[c] + y * w[4 + c] + z * w[8 + c] + w[12 + c];
            {   /* without a normal in the stream: the latched one */
                float nx = latched_normal[0], ny = latched_normal[1], nz = latched_normal[2], len;
                if (has_normal)
                    nx = f32(v + normal_off), ny = f32(v + normal_off + 4), nz = f32(v + normal_off + 8);
                for (int c = 0; c < 3; c++)
                    wn[c] = nx * w[c] + ny * w[4 + c] + nz * w[8 + c];
                len = sqrtf(wn[0] * wn[0] + wn[1] * wn[1] + wn[2] * wn[2]);
                if (len > 0)
                    for (int c = 0; c < 3; c++)
                        wn[c] /= len;
            }
            o->diffuse = light_vertex(wp, wn, o->diffuse, o->specular, has_diffuse, has_specular, lights, nlights);
            o->specular = 0;
        }
        /* Fog coordinate: eye depth for table fog, else the specular
         * alpha as the factor (no specular: no fog). */
        if (!*pretransformed && RS(RS_FOGTABLEMODE))
            o->fog = x * wv[2] + y * wv[6] + z * wv[10] + wv[14];
        else
            o->fog = has_specular ? (float)(o->specular >> 24) / 255.0f : 1.0f;
        for (int s = 0; s < 4; s++) {
            uint32_t set = set_of[s];
            if (gen[s]) {
                /* TCI_CAMERASPACENORMAL (1): the unit normal in camera
                 * space; TCI_CAMERASPACEPOSITION (2): the position. Three
                 * components, then the stage's texture transform. */
                float g[3] = { 0, 0, 0 }, len;
                if (gen[s] == 2) {
                    for (int c = 0; c < 3; c++)
                        g[c] = x * wv[c] + y * wv[4 + c] + z * wv[8 + c] + wv[12 + c];
                } else if (has_normal) {
                    float nx = f32(v + normal_off), ny = f32(v + normal_off + 4), nz = f32(v + normal_off + 8);
                    for (int c = 0; c < 3; c++)
                        g[c] = nx * wv[c] + ny * wv[4 + c] + nz * wv[8 + c];
                    len = sqrtf(g[0] * g[0] + g[1] * g[1] + g[2] * g[2]);
                    if (len > 0)
                        for (int c = 0; c < 3; c++)
                            g[c] /= len;
                }
                memcpy(o->tc[s], g, sizeof g);
                texture_transform(s, 3, o->tc[s]);
                continue;
            }
            if (set < ntc && set < 4)
                for (uint32_t c = 0; c < tc_n[set]; c++)
                    o->tc[s][c] = f32(v + tc_off[set] + 4 * c);
            if (!*pretransformed && set < ntc && set < 4)
                texture_transform(s, tc_n[set], o->tc[s]);
        }
    }
    return true;
}

/* The same draw for shaders/fvf.vert: the layout, transforms, texture
 * stages, material and lights as uniforms, and the game's vertex bytes
 * from the draw's first vertex on. False for an FVF fetch_fvf rejects. */
static bool fvf_gpu_job(uint32_t fvf, uint32_t base, uint32_t stride, uint32_t first, uint32_t count,
                        jsf_gpu_fvf *g)
{
    static const int src_rs[4] = { RS_DIFFUSEMATERIALSOURCE, RS_AMBIENTMATERIALSOURCE,
                                   RS_SPECULARMATERIALSOURCE, RS_EMISSIVEMATERIALSOURCE };
    jsf_fvf_uniforms *u = &g->u;
    fvf_layout l;
    uint32_t set_of[4], gen[4], lights[8];
    int rtw, rth, flags = 0, nlights = 0;

    if (!layout_fvf(fvf, &l))
        return false;
    if (!stride)
        stride = l.size;
    /* Lights and material only for a lit draw (filled below); the shader
     * reads them only then, and they are most of the block. */
    memset(g, 0, offsetof(jsf_gpu_fvf, u) + offsetof(jsf_fvf_uniforms, material));
    g->data = (const uint8_t *)XBOX_PTR(base + first * stride);
    g->bytes = count * stride + 64;     /* as for vertex programs */

    if (l.pre) flags |= JSF_FVF_PRE;
    if (l.has_diffuse) flags |= JSF_FVF_DIFFUSE;
    if (l.has_specular) flags |= JSF_FVF_SPECULAR;
    if (l.has_normal) flags |= JSF_FVF_NORMAL;
    if (!l.pre && RS(RS_LIGHTING)) flags |= JSF_FVF_LIT;
    if (!l.pre && RS(RS_FOGTABLEMODE)) flags |= JSF_FVF_FOGTABLE;
    u->layout0[1] = (int32_t)stride;
    u->layout0[2] = flags;
    u->layout0[3] = (int32_t)l.ntc;
    u->offs[0] = (int32_t)l.normal_off;
    u->offs[1] = (int32_t)l.diffuse_off;
    u->offs[2] = (int32_t)l.specular_off;
    stage_coords(l.pre, set_of, gen);
    for (int s = 0; s < 4; s++) {
        u->tc_off[s] = (int32_t)l.tc_off[s];
        u->tc_n[s] = (int32_t)l.tc_n[s];
        u->stage_set[s] = (int32_t)set_of[s];
        u->stage_gen[s] = (int32_t)gen[s];
        u->stage_tt[s] = (int32_t)TS(s, TSS_TEXTURETRANSFORMFLAGS);
        memcpy(u->tex[s], st.mat[TS_TEXTURE0 + s], sizeof u->tex[s]);
    }
    target_size(&rtw, &rth);
    u->rt[0] = (float)rtw;
    u->rt[1] = (float)rth;
    mat_mul(st.mat[TS_WORLD], st.mat[TS_VIEW], u->wv);
    mat_mul(u->wv, projection(), u->wvp);
    /* Reversed depth (renderer.c): w - z as its own column, in double from
     * the projection's columns, so the shader's 1 - z does not come from
     * subtracting two nearly equal floats. */
    for (int i = 0; i < 4; i++) {
        double acc = 0.0;
        for (int k = 0; k < 4; k++)
            acc += (double)u->wv[i * 4 + k] *
                   ((double)st.mat[TS_PROJECTION][k * 4 + 3] - (double)st.mat[TS_PROJECTION][k * 4 + 2]);
        u->rz[i] = (float)acc;
    }
    memcpy(u->world, st.mat[TS_WORLD], sizeof u->world);
    if (!(flags & JSF_FVF_LIT))
        return true;

    memset(u->material, 0, sizeof *u - offsetof(jsf_fvf_uniforms, material));
    memcpy(u->material, st.material, sizeof u->material);
    memcpy(u->normal, latched_normal, sizeof latched_normal);
    for (int k = 0; k < 4; k++)
        u->mat_src[k] = (int32_t)RS(src_rs[k]);
    unpack_d3dcolor(RS(RS_AMBIENT), u->ambient);
    nlights = enabled_lights(lights);
    u->light_info[0] = nlights;
    u->light_info[1] = RS(RS_COLORVERTEX) != 0;
    for (int i = 0; i < nlights; i++) {
        float (*o)[4] = u->light[i];
        uint32_t L[26];
        float dl;

        /* D3DLIGHT8 in words, as light_vertex reads them */
        for (int k = 0; k < 26; k++)
            L[k] = MEM32(lights[i] + 4 * k);
        dl = sqrtf(lf(L[16]) * lf(L[16]) + lf(L[17]) * lf(L[17]) + lf(L[18]) * lf(L[18]));
        o[0][0] = (float)L[0];
        o[0][1] = lf(L[19]);
        o[0][2] = lf(L[20]);
        for (int c = 0; c < 3; c++) {
            o[1][c] = lf(L[1 + c]);
            o[2][c] = lf(L[9 + c]);
            o[3][c] = lf(L[13 + c]);
            o[4][c] = lf(L[16 + c]);
        }
        if (L[0] == 3)                  /* directional: unit, towards the light */
            for (int c = 0; c < 3; c++)
                o[4][c] = dl > 0 ? -lf(L[16 + c]) / dl : -lf(L[16 + c]);
        o[5][0] = lf(L[21]);
        o[5][1] = lf(L[22]);
        o[5][2] = lf(L[23]);
        o[5][3] = dl;
        o[6][0] = cosf(lf(L[24]) * 0.5f);
        o[6][1] = cosf(lf(L[25]) * 0.5f);
    }
    return true;
}

static uint32_t pack_color(const float *c)
{
    uint32_t r[4];
    for (int i = 0; i < 4; i++) {
        float v = c[i] != c[i] ? 0.0f : c[i] < 0.0f ? 0.0f : c[i] > 1.0f ? 1.0f : c[i];
        r[i] = (uint32_t)(v * 255.0f + 0.5f);
    }
    return (r[3] << 24) | (r[0] << 16) | (r[1] << 8) | r[2];
}

/* Run the current vertex program over vertices [first, first + count).
 * base/stride describe stream 0 (a user-pointer draw passes its own); the
 * other streams come from SetStreamSource.
 *
 * The XDK ends every program with its viewport transform: oPos.xyz =
 * clip.xyz / w * c[58] + c[59] (D3D's c[-38]/c[-37]), which the hardware
 * mirrors from the viewport. We supply those two constants and undo the
 * transform to get the clip-space position the renderer takes. */
typedef struct vsh_job {
    const jsf_vsh_program *p;
    uint32_t handle;
    uint32_t sbase[16], sstride[16], first;
    float scale[3], offset[3], zs;
    jsf_vertex *out;
} vsh_job;

/* One vertex's inputs, as its declaration describes them. */
static void vsh_inputs(const vsh_job *j, uint32_t i, float in[JSF_VSH_INPUTS][4])
{
    const jsf_vsh_program *p = j->p;

    for (int r = 0; r < JSF_VSH_INPUTS; r++) {
        const jsf_vsh_input *in_r = &p->input[r];
        if (!(p->inputs_read & (1u << r)))
            continue;
        if (in_r->present && j->sbase[in_r->stream]) {
            uint32_t va = j->sbase[in_r->stream] + (j->first + i) * j->sstride[in_r->stream] + in_r->offset;
            jsf_vsh_fetch(in_r->type, (const uint8_t *)XBOX_PTR(va), in[r]);
        } else {
            in[r][0] = in[r][1] = in[r][2] = 0.0f;
            in[r][3] = 1.0f;
        }
    }
}

/* One vertex's outputs into the renderer's vertex. */
static void vsh_unpack(const vsh_job *j, uint32_t i, float in[JSF_VSH_INPUTS][4], float o[VSH_OUTPUTS][4])
{
    const jsf_vsh_program *p = j->p;
    jsf_vertex *v = &j->out[i];
    float cw = o[VSH_OPOS][3];

    {   /* JSF_VSH_BAD=n: for the first n vertices that land far outside
         * the screen, log the inputs and re-run with an instruction trace. */
        static int budget = -1;
        static SDL_AtomicInt left;
        float x = (o[VSH_OPOS][0] - j->offset[0]) / j->scale[0];
        if (budget < 0) {
            budget = getenv("JSF_VSH_BAD") ? atoi(getenv("JSF_VSH_BAD")) : 0;
            SDL_SetAtomicInt(&left, budget);
        }
        if (budget > 0 && (fabsf(x) > 50.0f || !(cw == cw)) && SDL_AddAtomicInt(&left, -1) > 0) {
            static SDL_Mutex *mx;
            float o2[VSH_OUTPUTS][4];
            if (!mx) mx = SDL_CreateMutex();
            SDL_LockMutex(mx);
            SDL_Log("vsh bad: program 0x%08x vertex %u (%u insns) oPos %g %g %g %g frame %llu", j->handle,
                    j->first + i, p->count, o[VSH_OPOS][0], o[VSH_OPOS][1], o[VSH_OPOS][2], o[VSH_OPOS][3],
                    (unsigned long long)jsf_gfx_frame_count());
            for (int r = 0; r < JSF_VSH_INPUTS; r++)
                if (p->inputs_read & (1u << r))
                    SDL_Log("vsh bad:   v%d type 0x%02x stream %u +%u = %g %g %g %g", r, p->input[r].type,
                            p->input[r].stream, p->input[r].offset, in[r][0], in[r][1], in[r][2], in[r][3]);
            jsf_vsh_trace = true;
            jsf_vsh_run(p, (const float (*)[4])in, vconst, o2);
            jsf_vsh_trace = false;
            SDL_UnlockMutex(mx);
        }
    }
    v->pos[0] = (o[VSH_OPOS][0] - j->offset[0]) / j->scale[0] * cw;
    v->pos[1] = (o[VSH_OPOS][1] - j->offset[1]) / j->scale[1] * cw;
    v->pos[2] = (o[VSH_OPOS][2] - j->offset[2]) / j->zs * cw;
    v->pos[3] = cw;
    v->diffuse = pack_color(o[VSH_OD0]);
    v->specular = pack_color(o[VSH_OD1]);
    v->fog = o[VSH_OFOG][0];
    v->psize = point_size(o[VSH_OPTS][0], 0.0f, false);
    for (int t = 0; t < 4; t++)
        memcpy(v->tc[t], o[VSH_OT0 + t], sizeof v->tc[t]);
}

/* Vertices [lo, hi) of a job: fetch the inputs, run the program, unpack.
 * Four at a time (jsf_vsh_run4), the last group padded with its last
 * vertex; a program that writes constants one by one, in order. */
static void vsh_range(void *ctx, uint32_t lo, uint32_t hi)
{
    const vsh_job *j = ctx;
    const jsf_vsh_program *p = j->p;
    float in[4][JSF_VSH_INPUTS][4], o[4][VSH_OUTPUTS][4];

    for (int l = 0; l < 4; l++)
        for (int r = 0; r < JSF_VSH_INPUTS; r++) {
            in[l][r][0] = in[l][r][1] = in[l][r][2] = 0.0f;
            in[l][r][3] = 1.0f;
        }
    if (p->writes_constants) {
        for (uint32_t i = lo; i < hi; i++) {
            vsh_inputs(j, i, in[0]);
            jsf_vsh_run(p, (const float (*)[4])in[0], vconst, o[0]);
            vsh_unpack(j, i, in[0], o[0]);
        }
        return;
    }
    for (uint32_t i = lo; i < hi; i += 4) {
        uint32_t n = hi - i < 4 ? hi - i : 4;
        for (uint32_t l = 0; l < 4; l++)
            vsh_inputs(j, i + (l < n ? l : n - 1), in[l]);
        jsf_vsh_run4(p, (const float (*)[JSF_VSH_INPUTS][4])in, vconst, o);
        for (uint32_t l = 0; l < n; l++)
            vsh_unpack(j, i + l, in[l], o[l]);
    }
}

/* Run the current vertex program over vertices [first, first + count).
 * base/stride describe stream 0 (a user-pointer draw passes its own); the
 * other streams come from SetStreamSource. Vertices are independent, so a
 * large draw is spread over worker threads, unless the program writes the
 * constant file (that persists from vertex to vertex, so order matters).
 *
 * The XDK ends every program with its viewport transform: oPos.xyz =
 * clip.xyz / w * c[58] + c[59] (D3D's c[-38]/c[-37]), which the hardware
 * mirrors from the viewport. We supply those two constants and undo the
 * transform to get the clip-space position the renderer takes. */
/* The constant file a program runs with: the game's (the library's shadow
 * of it), and in c[58] and c[59] the viewport transform the XDK ends every
 * program with, as the hardware mirrors it from the viewport. Returns that
 * transform's scale and offset, and the depth scale to undo it with.
 *
 * c[58]/c[59] are written only for a program that reads them directly. A
 * program that does not may keep its own data there: Mad Dash Recomp's
 * skinning program reads bone matrices through a0 across the whole file,
 * and a bone in c[57-59] overwritten with the viewport flung its vertices
 * millions of units out. */
static void vsh_constants(const jsf_vsh_program *p, float scale[3], float offset[3], float *zs_out)
{
    float x = 0, y = 0, w = 640, h = 480, zs = 16777215.0f, zo = 0;
    int rtw, rth;

    memcpy(vconst, (const void *)XBOX_PTR(VSH_SHADOW), sizeof vconst);
    target_size(&rtw, &rth);
    if (st.have_viewport) {
        x = (float)st.vp_x; y = (float)st.vp_y; w = (float)st.vp_w; h = (float)st.vp_h;
        zs = 16777215.0f * (st.vp_maxz - st.vp_minz);
        zo = 16777215.0f * st.vp_minz;
    } else {
        w = (float)rtw; h = (float)rth;
    }
    scale[0] = w * 0.5f; scale[1] = -h * 0.5f; scale[2] = zs;
    offset[0] = x + w * 0.5f + 0.53125f; offset[1] = y + h * 0.5f + 0.53125f; offset[2] = zo;
    for (int k = 0; k < 3; k++) {
        if (p->viewport_read & 1)
            vconst[58][k] = scale[k];
        if (p->viewport_read & 2)
            vconst[59][k] = offset[k];
    }
    if ((p->viewport_read & 3) == 3) {
        /* Widescreen (view_widen): the program's x/w scaled by k and moved
         * by a (1 - k), as the viewport transform it ends with; read back
         * through the unchanged scale and offset, the clip x is k x + a (1 - k) w. */
        float wk, wa;
        view_widen(&wk, &wa);
        vconst[58][0] = scale[0] * wk;
        vconst[59][0] = offset[0] + wa * (1.0f - wk) * scale[0];
    }
    *zs_out = zs != 0.0f ? zs : 1.0f;
}

/* The same draw for shaders/vsh.vert: the constants, the viewport
 * transform, and the streams the program reads as the game's bytes from
 * the draw's first vertex on. */
static void vsh_gpu_job(const jsf_vsh_program *p, uint32_t base, uint32_t stride, uint32_t first,
                        uint32_t count, jsf_gpu_vsh *g)
{
    uint32_t sbase[16], sstride[16];
    float zs;

    memset(g, 0, sizeof *g);
    vsh_constants(p, g->vp_scale, g->vp_offset, &zs);
    g->vp_offset[3] = zs;
    g->constants = (const float (*)[4])vconst;
    g->consts_read = p->consts_read;
    g->program = p->gpu_program;
    g->count = p->count;
    for (int s = 0; s < 16; s++) {
        sbase[s] = st.vbs[s] ? MEM32(st.vbs[s] + 4) | 0x80000000u : 0;
        sstride[s] = st.strides[s];
    }
    sbase[0] = base;
    sstride[0] = stride;
    for (int r = 0; r < JSF_VSH_INPUTS; r++) {
        const jsf_vsh_input *in = &p->input[r];
        uint32_t s = in->stream & 15;
        g->input[r][0] = -1;
        if (!(p->inputs_read & (1u << r)) || !in->present || !sbase[s])
            continue;
        if (!g->stream_bytes[s]) {
            g->stream_data[s] = (const uint8_t *)XBOX_PTR(sbase[s] + first * sstride[s]);
            /* the last vertex's attributes may run past its stride */
            g->stream_bytes[s] = count * sstride[s] + 64;
        }
        g->input[r][0] = (int32_t)s;
        g->input[r][1] = (int32_t)sstride[s];
        g->input[r][2] = in->offset;
        g->input[r][3] = in->type;
    }
    /* Where the draw is: its first and last vertex through the program on
     * the CPU (a GPU program writes no constants, so the file is safe).
     * Frame interpolation pairs alike draws by these: episode 4's alike
     * battleships read all 192 registers through a0, and by constants a
     * ship looked no nearer its own last frame than another ship. */
    if (count) {
        vsh_job j;
        float in[JSF_VSH_INPUTS][4], out[VSH_OUTPUTS][4];
        memset(&j, 0, sizeof j);
        j.p = p;
        j.first = first;
        memcpy(j.sbase, sbase, sizeof sbase);
        memcpy(j.sstride, sstride, sizeof sstride);
        for (int k = 0; k < 2; k++) {
            vsh_inputs(&j, k ? count - 1 : 0, in);
            jsf_vsh_run(p, (const float (*)[4])in, vconst, out);
            memcpy(g->anchor[k], out[VSH_OPOS], sizeof g->anchor[k]);
        }
        g->anchored = true;
    }
}

/* Vertex programs go to the GPU when the setting asks for it, and the
 * program can (it does not write constants) and has been handed over. */
static bool use_gpu_vsh(jsf_vsh_program *p)
{
    if (!jsf_settings_get()->gpu_vertex || jsf_gfx_vertex_shader_failed(false) || p->writes_constants)
        return false;
    if (p->gpu_program < 0) {
        static uint32_t code[8 * JSF_VSH_MAX_INSNS];
        if (!jsf_vsh_gpu_code(p, code))
            return false;
        p->gpu_program = jsf_gfx_vsh_program(code, p->count);
        if (p->gpu_program < 0) {
            p->gpu_program = -2;        /* the renderer cannot */
            return false;
        }
    }
    return p->gpu_program >= 0;
}

static bool fetch_vsh(const jsf_vsh_program *p, uint32_t base, uint32_t stride,
                      uint32_t first, uint32_t count, jsf_vertex *out)
{
    vsh_job j;
    uint64_t t0;

    vsh_constants(p, j.scale, j.offset, &j.zs);
    j.p = p;
    j.handle = st.vshader;
    j.first = first;
    j.out = out;
    for (int s = 0; s < 16; s++) {
        j.sbase[s] = st.vbs[s] ? MEM32(st.vbs[s] + 4) | 0x80000000u : 0;
        j.sstride[s] = st.strides[s];
    }
    j.sbase[0] = base;
    j.sstride[0] = stride;

    t0 = SDL_GetPerformanceCounter();
    if (p->writes_constants)
        vsh_range(&j, 0, count);
    else
        jsf_vsh_parallel(count, vsh_range, &j);

    /* Once a second: how many vertices the programs ran on, and the time. */
    {
        static uint64_t ticks, verts, since;
        uint64_t now = SDL_GetPerformanceCounter(), f = SDL_GetPerformanceFrequency();
        ticks += now - t0;
        verts += count;
        if (!since)
            since = now;
        if (now - since >= f) {
            SDL_Log("vsh: %llu vertices/s, %.1f ms/s in vertex programs",
                    (unsigned long long)(verts * f / (now - since)),
                    1000.0 * (double)ticks / (double)(now - since));
            ticks = verts = 0;
            since = now;
        }
    }
    return true;
}

/* Turn a D3DPRIMITIVETYPE run of n vertices into list indices. Returns the
 * topology (0 triangles, 1 lines, 2 points, 3 triangle strip) and the index
 * count. Strips go to the GPU as strips: the same triangles, with the same
 * alternating winding, from a third of the indices. */
static uint32_t build_indices(uint32_t type, const uint32_t *in, uint32_t n, uint32_t *out, uint8_t *topology)
{
    uint32_t k = 0;
    *topology = 0;
    switch (type) {
    case 1: *topology = 2; for (uint32_t i = 0; i < n; i++) out[k++] = in[i]; break;
    case 2: *topology = 1; for (uint32_t i = 0; i + 1 < n; i += 2) { out[k++] = in[i]; out[k++] = in[i + 1]; } break;
    case 3: case 4:
        *topology = 1;
        for (uint32_t i = 0; i + 1 < n; i++) { out[k++] = in[i]; out[k++] = in[i + 1]; }
        if (type == 3 && n > 2) { out[k++] = in[n - 1]; out[k++] = in[0]; }
        break;
    case 5: for (uint32_t i = 0; i + 2 < n; i += 3) { out[k++] = in[i]; out[k++] = in[i + 1]; out[k++] = in[i + 2]; } break;
    case 6:
        *topology = 3;
        if (n >= 3) {
            memcpy(out, in, n * sizeof *out);
            k = n;
        }
        break;
    case 7: case 10:
        for (uint32_t i = 1; i + 1 < n; i++) { out[k++] = in[0]; out[k++] = in[i]; out[k++] = in[i + 1]; }
        break;
    case 8:
        for (uint32_t i = 0; i + 3 < n; i += 4) {
            out[k++] = in[i]; out[k++] = in[i + 1]; out[k++] = in[i + 2];
            out[k++] = in[i]; out[k++] = in[i + 2]; out[k++] = in[i + 3];
        }
        break;
    case 9:
        for (uint32_t i = 0; i + 3 < n; i += 2) {
            out[k++] = in[i];     out[k++] = in[i + 1]; out[k++] = in[i + 2];
            out[k++] = in[i + 1]; out[k++] = in[i + 3]; out[k++] = in[i + 2];
        }
        break;
    default:
        break;
    }
    return k;
}

/* Draw a point list as quads of each vertex's psize pixels, square on the
 * screen, the way the hardware rasterizes points. With POINTSPRITEENABLE the
 * texture coordinates run from (0, 0) at the top left to (1, 1). */
static void draw_points(jsf_draw *d, const jsf_vertex *v, const uint32_t *order, uint32_t n)
{
    static jsf_vertex *qv;
    static uint32_t *qi, cap;
    bool sprite = RS(RS_POINTSPRITEENABLE) != 0;
    float vw = d->viewport[2] > 0.0f ? d->viewport[2] : 1.0f, vh = d->viewport[3] > 0.0f ? d->viewport[3] : 1.0f;

    if (n > cap) {
        cap = n * 2;
        qv = SDL_realloc(qv, cap * 4 * sizeof *qv);
        qi = SDL_realloc(qi, cap * 6 * sizeof *qi);
    }
    for (uint32_t i = 0; i < n; i++) {
        const jsf_vertex *p = &v[order[i]];
        /* Half the size in clip units: 2 / viewport pixels per pixel. */
        float hx = p->psize / vw * p->pos[3], hy = p->psize / vh * p->pos[3];
        for (int c = 0; c < 4; c++) {
            jsf_vertex *o = &qv[i * 4 + c];
            float sx = (c & 1) ? 1.0f : 0.0f, sy = (c & 2) ? 1.0f : 0.0f;
            *o = *p;
            o->pos[0] += (sx * 2.0f - 1.0f) * hx;
            o->pos[1] -= (sy * 2.0f - 1.0f) * hy;
            if (sprite)
                for (int s = 0; s < 4; s++) {
                    o->tc[s][0] = sx;
                    o->tc[s][1] = sy;
                    o->tc[s][2] = 0.0f;
                    o->tc[s][3] = 1.0f;
                }
        }
        qi[i * 6 + 0] = i * 4;     qi[i * 6 + 1] = i * 4 + 1; qi[i * 6 + 2] = i * 4 + 2;
        qi[i * 6 + 3] = i * 4 + 1; qi[i * 6 + 4] = i * 4 + 3; qi[i * 6 + 5] = i * 4 + 2;
    }
    d->ps.topology = 0;
    d->ps.cull = 0;             /* points have no facing */
    jsf_gfx_draw(d, qv, n * 4, qi, n * 6);
}

static bool fvf_on_gpu_job(uint32_t base, uint32_t stride, uint32_t first, uint32_t count, jsf_gpu_fvf *g)
{
    Uint64 t = SDL_GetTicksNS();
    bool ok = fvf_gpu_job(st.vshader, base, stride, first, count, g);
    perf_ns[PERF_FVF] += SDL_GetTicksNS() - t;
    return ok;
}

static bool timed_fvf(uint32_t fvf, uint32_t base, uint32_t stride, uint32_t first, uint32_t count,
                      jsf_vertex *out, bool *pre)
{
    Uint64 t = SDL_GetTicksNS();
    bool ok = fetch_fvf(fvf, base, stride, first, count, out, pre);
    perf_ns[PERF_FVF] += SDL_GetTicksNS() - t;
    return ok;
}

/* Widescreen (src/guest/widescreen.c): whether this draw is in screen
 * space -- the HUD, menus, text, and the game's own 2D -- and if so the
 * bounds of its vertices, in the game's pixels. Jedi Starfighter draws its
 * menus pretransformed (FVF XYZRHW) and its HUD in 3D through an
 * orthographic projection onto the screen's pixels (hud_ortho). */
static bool screen_box(uint32_t base, uint32_t stride, uint32_t first, uint32_t count, float box[4])
{
    bool pre;
    float wvp[16];
    int rtw = 640, rth = 480;

    if (!count || count > 4096 || (st.vshader & 1))
        return false;
    pre = (st.vshader & 0x00E) == 0x004;
    if (!pre) {
        float wv[16];
        if (!hud_ortho())
            return false;
        mat_mul(st.mat[TS_WORLD], st.mat[TS_VIEW], wv);
        mat_mul(wv, st.mat[TS_PROJECTION], wvp);
        target_size(&rtw, &rth);
    }
    box[0] = box[1] = 1e9f;
    box[2] = box[3] = -1e9f;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t v = base + (first + i) * stride;
        float p[2];
        if (pre) {
            p[0] = f32(v);
            p[1] = f32(v + 4);
        } else {
            float x = f32(v), y = f32(v + 4), z = f32(v + 8), c[4];
            for (int k = 0; k < 4; k++)
                c[k] = x * wvp[k] + y * wvp[4 + k] + z * wvp[8 + k] + wvp[12 + k];
            if (c[3] == 0.0f)
                return false;
            p[0] = (c[0] / c[3] + 1.0f) * 0.5f * (float)rtw;
            p[1] = (1.0f - c[1] / c[3]) * 0.5f * (float)rth;
        }
        box[0] = SDL_min(box[0], p[0]);
        box[1] = SDL_min(box[1], p[1]);
        box[2] = SDL_max(box[2], p[0]);
        box[3] = SDL_max(box[3], p[1]);
    }
    return true;
}

static bool hud_sprite(uint32_t base, uint32_t stride, uint32_t first, uint32_t count, float box[4])
{
    /* nothing at 4:3, nor on a menu screen shown at 4:3: drawn as the game
     * makes it; nor into the shadow map */
    if (!jsf_widescreen_active() || depth_only_pass())
        return false;
    return screen_box(base, stride, first, count, box);
}

/* The HUD on a screen wider than 16:9. The game lays its HUD out for 16:9,
 * squeezing each piece by 0.75 about the middle in a score of places, so on
 * a wider screen its sprites come out stretched; each is squeezed again, by
 * 16:9 over the screen's width. About the middle (Display > HUD Centered:
 * the 16:9 layout in the middle of the screen), or with Edges, for a sprite
 * in the top or bottom third: about the screen's left edge if it starts in
 * the left third and does not reach the right third, about the right edge
 * for the mirror case, else about the middle. The radar and the gauges go
 * out to the sides, whole; menus and story text (across the middle) stay,
 * and so does all of a menu's or a cutscene's frame (hud_menu). A
 * sprite as wide as the screen (a background) is left as it is. Things
 * placed by the camera (the reticle, lock-on marks) are not sprites of the
 * routine. The factor in *k (1: none) and the point it is about, in
 * normalised x (-1 left, 0 middle, 1 right), in *anchor. */
/* Where a HUD piece with these bounds (x0, y0, x1, y1, the game's pixels)
 * is squeezed toward: -1 the left edge, 1 the right, 0 the middle. With
 * HUD Edges, a piece in the top or bottom third and in a side third goes
 * to that side, unless a menu is up; so does a marker against a side. */
/* The big HUD pieces (90 by 90 or more) put against a side this frame,
 * so far (in_big_piece): a small piece goes to a side with the
 * side-thirds rule only inside one of them, as the corner panels' lights
 * and digits are; target markers, drawn before every panel, never. A target bracket (four corners of 15x16,
 * each its own draw) straddling the line between the middle and the
 * bottom part split in two: its lower corners went to the side. */

/* Whether a piece belongs to a big one put against side a: its middle
 * inside it. Not all of it: the red ship's yellow meter (a strip along the
 * left panel's right side) reaches past the panel's box. */
static bool in_big_piece(const float b[4], float a)
{
    float cx = 0.5f * (b[0] + b[2]), cy = 0.5f * (b[1] + b[3]);

    /* This frame's and the last's: some of a panel's pieces are drawn
     * before it (the green diamond by the left panel). Target markers,
     * known by their place (hud_marker_draw), never get here: they had
     * taken the tutorial's controller picture (big, top right) for a
     * panel. */
    for (int f = 0; f < 2; f++)
        for (int i = 0; i < nbig_pieces[f]; i++) {
            const float *p = big_pieces[f][i].b;
            if (big_pieces[f][i].anchor == a && cx >= p[0] - 8.0f && cx <= p[2] + 8.0f &&
                cy >= p[1] - 8.0f && cy <= p[3] + 8.0f)
                return true;
        }
    return false;
}

/* Whether a piece's middle is well inside a big piece put against a side,
 * drawn before it this frame (within 80% of the way from the big piece's
 * middle to its edges, each way); its side in *a. A panel's own pieces
 * are: the power selector that comes up in the left panel, new to it, its
 * middle near the panel's. A target's marker over a panel sits at its rim
 * (the yellow arc on the right panel's top edge). */
static bool deep_in_panel(const float b[4], float *a)
{
    float cx = 0.5f * (b[0] + b[2]), cy = 0.5f * (b[1] + b[3]);

    for (int i = 0; i < nbig_pieces[big_fill]; i++) {
        const float *p = big_pieces[big_fill][i].b;
        float hx = 0.5f * (p[2] - p[0]), hy = 0.5f * (p[3] - p[1]);
        if (hx > 0.0f && hy > 0.0f && SDL_fabsf(cx - 0.5f * (p[0] + p[2])) < 0.8f * hx &&
            SDL_fabsf(cy - 0.5f * (p[1] + p[3])) < 0.8f * hy) {
            *a = big_pieces[big_fill][i].anchor;
            return true;
        }
    }
    return false;
}

/* Whether a piece's middle is inside a big piece put against either side. */
static bool in_a_panel(const float b[4])
{
    return in_big_piece(b, -1.0f) || in_big_piece(b, 1.0f);
}

static float side_piece(const float b[4], float a)
{
    float w = b[2] - b[0], h = b[3] - b[1];

    /* the corner panels are 96 to 164 each way; the lead triangle,
     * turned, can be 64 square and is no panel */
    if (w >= 90.0f && h >= 90.0f) {
        int f = big_fill, i;
        for (i = 0; i < nbig_pieces[f]; i++)
            if (!memcmp(big_pieces[f][i].b, b, sizeof big_pieces[f][i].b))
                break;
        if (i == nbig_pieces[f] && i < MAX_BIG_PIECES) {
            memcpy(big_pieces[f][i].b, b, sizeof big_pieces[f][i].b);
            big_pieces[f][i].anchor = a;
            nbig_pieces[f]++;
        }
        return a;
    }
    if (!in_big_piece(b, a))
        return 0.0f;
    {   /* remembered as a panel's (panel_part) */
        int f = big_fill, i;
        for (i = 0; i < npanel_parts[f]; i++)
            if (!memcmp(panel_parts[f][i].b, b, sizeof panel_parts[f][i].b))
                break;
        if (i == npanel_parts[f] && i < MAX_PANEL_PARTS) {
            memcpy(panel_parts[f][i].b, b, sizeof panel_parts[f][i].b);
            panel_parts[f][i].anchor = a;
            npanel_parts[f]++;
        }
    }
    return a;
}

/* A piece a panel had last frame or this one, where it was (within a
 * pixel); its side in *a. */
static bool panel_part(const float b[4], float *a)
{
    for (int f = 0; f < 2; f++)
        for (int i = 0; i < npanel_parts[f]; i++) {
            const float *p = panel_parts[f][i].b;
            if (SDL_fabsf(p[0] - b[0]) <= 1.0f && SDL_fabsf(p[1] - b[1]) <= 1.0f &&
                SDL_fabsf(p[2] - b[2]) <= 1.0f && SDL_fabsf(p[3] - b[3]) <= 1.0f) {
                *a = panel_parts[f][i].anchor;
                return true;
            }
        }
    return false;
}

static float hud_anchor(const float b[4], int rtw, int rth)
{
    float w3 = (float)rtw / 3.0f;
    float cy = 0.5f * (b[1] + b[3]);

    /* A marker that points at a target off the screen: a small piece on
     * the way from the middle toward a target the game gave an arrow
     * (jsf_widescreen_arrow_at). Not by its place alone: near the side of
     * the 4:3 picture are lead triangles, brackets and a big ship's
     * subsystem pointers too, and they came apart. */
    /* Only near the 4:3 picture's border, where the game puts the arrows,
     * and not a corner panel's own piece: the red ship's ring pieces lay
     * on the way to a target off the screen at the lower left, were taken
     * for its arrow, and left their panel. */
    float cx = 0.5f * (b[0] + b[2]), cy0 = 0.5f * (b[1] + b[3]);
    bool near_border = cx < 0.15f * (float)rtw || cx > 0.85f * (float)rtw || cy0 < 0.15f * (float)rth ||
                       cy0 > 0.85f * (float)rth;
    /* A target's marker, as the game says (the sprite it draws, on the
     * stack): about the middle with the 3D it marks, or, an arrow, where
     * the game put it on the border. Guessing it from where its pieces
     * were (close around a target, over a panel or not) took panels'
     * pieces for markers' and markers' for panels'. */
    if (hud_marker_draw) {
        /* the arrow, all its pieces, where its widget is on the border
         * (placed in the wide picture's x squeezed: widescreen.c); the rest
         * of a marker about the middle */
        if (!isnan(hud_marker_arrow))
            return hud_marker_arrow;
        return 0.0f;
    }
    if (!hud_menu() && b[2] - b[0] < (float)rtw / 5.0f && near_border && !in_a_panel(b) &&
        jsf_widescreen_arrow_at(cx, cy0, rtw, rth)) {
        /* the game placed it on the 4:3 border in the wide picture's x,
         * squeezed (widescreen.c): its middle goes where that x is on the
         * wide screen, along the top and bottom too */
        return (b[0] + b[2]) / (float)rtw - 1.0f;
    }
    /* HUD Edges: a piece centered in the bottom part of the screen (below
     * the middle sixth, where the crosshair and the brackets are) and in a
     * side third goes to that side: the two corner panels, the target
     * display and its label. The top keeps the game's layout: the wingmen's
     * command panel slides in there from the right, crossed into the right
     * third and jumped to the side once open (owner's report), and the
     * tutorial's controller picture is no corner panel either. */
    if (!jsf_settings_get()->hud_edges || hud_menu() || cy < 0.58f * (float)rth)
        return 0.0f;
    if (b[0] < w3 && b[2] <= 2.0f * w3)
        return side_piece(b, -1.0f);
    if (b[2] > 2.0f * w3 && b[0] >= w3)
        return side_piece(b, 1.0f);
    return 0.0f;
}

/* Where a piece goes, by the frame's rules: play's sides (hud_anchor) in
 * play, recorded for the screens over play; over play, the middle, unless
 * the piece is one play last put against a side. */
static float piece_anchor(const float b[4], int rtw, int rth, bool record)
{
    float a;

    if (overlay_screen) {
        int r = play_fill ^ 1;
        for (int i = 0; i < nplay_pieces[r]; i++) {
            const float *p = play_pieces[r][i].b;
            if (SDL_fabsf(p[0] - b[0]) <= 2.0f && SDL_fabsf(p[1] - b[1]) <= 2.0f &&
                SDL_fabsf(p[2] - b[2]) <= 2.0f && SDL_fabsf(p[3] - b[3]) <= 2.0f)
                return play_pieces[r][i].anchor;
        }
        return 0.0f;
    }
    a = hud_anchor(b, rtw, rth);
    if (record && a != 0.0f && nplay_pieces[play_fill] < MAX_PLAY_PIECES) {
        memcpy(play_pieces[play_fill][nplay_pieces[play_fill]].b, b, 4 * sizeof *b);
        play_pieces[play_fill][nplay_pieces[play_fill]++].anchor = a;
    }
    return a;
}

/* A screen-space draw's squeeze under the rules of state s (0 play, 1 a
 * screen over play, 2 a menu at 4:3), as hud_squeeze would give it. */
static void squeeze_for(const flat_rec *r, int s, float *k, float *at)
{
    int rtw, rth;
    bool over = overlay_screen;

    *k = 1.0f;
    *at = 0.0f;
    if (s == 2)
        return;
    target_size(&rtw, &rth);
    if (r->full) {
        if (s == 1 && r->tex)
            *k = jsf_widescreen_k();
        return;
    }
    *k = jsf_widescreen_k();
    overlay_screen = s == 1;        /* piece_anchor's rules for s, recording nothing */
    hud_marker_draw = r->marker;
    hud_marker_arrow = r->arrow;
    *at = piece_anchor(r->b, rtw, rth, false);
    hud_marker_draw = false;
    hud_marker_arrow = NAN;
    overlay_screen = over;
}

static void resqueeze_frame(int s)
{
    for (uint32_t i = 0; i < nflat_recs; i++) {
        flat_rec *r = &flat_recs[i];
        jsf_vertex *v = jsf_gfx_frame_vertices(r->v0, r->nv);
        float k, at;
        if (!v || r->k == 0.0f)
            continue;
        squeeze_for(r, s, &k, &at);
        if (k == r->k && at == r->at)
            continue;
        for (uint32_t j = 0; j < r->nv; j++) {
            float w = v[j].pos[3];
            float x = r->at * w + (v[j].pos[0] - r->at * w) / r->k;    /* as the game made it */
            v[j].pos[0] = at * w + (x - at * w) * k;
        }
        r->k = k;
        r->at = at;
    }
}

/* A target's markings are many small draws: the lock-on bracket in pieces
 * of one texture (the yellow one four 15x16 corners, the green one eight
 * pieces of an atlas), and around it pieces of other textures (the lead
 * arrow, the health and shield arcs); a target off the screen gets an arrow
 * and arcs at the side instead, no bracket. The side rules, piece by piece
 * (the lead triangle, near the side of the 4:3 picture, took the
 * off-screen markers' rule and crossed to the bracket's other side),
 * split them: near the side of the 4:3 picture the outer pieces went to the
 * side of the wide one and the inner ones stayed. At the end of the frame
 * the small pieces outside the corner panels are grouped by distance
 * (within 32 of the game's pixels of each other); a group with a piece put
 * against a side goes whole: with a bracket in it (two pieces of one
 * texture) about the middle, where the ship is; without, the marker of a
 * target off the screen, to that side. */
#define MAX_GROUPED 512
static void keep_groups_whole(void)
{
    static uint16_t idx[MAX_GROUPED], parent[MAX_GROUPED];
    uint32_t n = 0;
    int rtw, rth;

    target_size(&rtw, &rth);

    for (uint32_t i = 0; i < nflat_recs && n < MAX_GROUPED; i++) {
        const flat_rec *r = &flat_recs[i];
        /* not the corner panels (big pieces against a side) nor their
         * parts; the lead triangle, turned, can be 64 square itself */
        /* a target's marker's pieces alone (hud_marker_draw); a panel's are
         * left with their panel */
        if (!r->marker || r->full || !r->tex0 || r->k == 0.0f ||
            r->b[2] - r->b[0] >= 0.3f * (float)rtw || r->b[3] - r->b[1] >= 0.3f * (float)rth)
            continue;
        idx[n] = (uint16_t)i;
        parent[n] = (uint16_t)n;
        n++;
    }
    for (uint32_t a = 0; a < n; a++)
        for (uint32_t b = a + 1; b < n; b++) {
            const float *p = flat_recs[idx[a]].b, *q = flat_recs[idx[b]].b;
            uint32_t ra = a, rb = b;
            if (p[0] > q[2] + 32.0f || q[0] > p[2] + 32.0f || p[1] > q[3] + 32.0f || q[1] > p[3] + 32.0f)
                continue;
            while (parent[ra] != ra)
                ra = parent[ra];
            while (parent[rb] != rb)
                rb = parent[rb];
            if (ra != rb)
                parent[rb] = (uint16_t)ra;
        }
    for (uint32_t g = 0; g < n; g++) {
        float side = 0.0f, to;
        bool bracket = false;
        uint32_t members = 0;

        if (parent[g] != g)
            continue;
        for (uint32_t a = 0; a < n; a++) {
            uint32_t ra = a;
            while (parent[ra] != ra)
                ra = parent[ra];
            if (ra != g)
                continue;
            members++;
            if (side == 0.0f)
                side = flat_recs[idx[a]].at;
            for (uint32_t b = a + 1; b < n && !bracket; b++)
                if (flat_recs[idx[b]].tex0 == flat_recs[idx[a]].tex0) {
                    uint32_t rb = b;
                    while (parent[rb] != rb)
                        rb = parent[rb];
                    bracket = rb == g;
                }
        }
        if (members < 2 || side == 0.0f)
            continue;
        to = bracket ? 0.0f : side;
        for (uint32_t a = 0; a < n; a++) {
            uint32_t ra = a;
            flat_rec *q = &flat_recs[idx[a]];
            jsf_vertex *v;
            while (parent[ra] != ra)
                ra = parent[ra];
            if (ra != g || q->at == to || !(v = jsf_gfx_frame_vertices(q->v0, q->nv)))
                continue;
            for (uint32_t m = 0; m < q->nv; m++)    /* k x + a(1-k)w, a from q->at to 'to' */
                v[m].pos[0] += (to - q->at) * v[m].pos[3] * (1.0f - q->k);
            q->at = to;
        }
    }
}

static void hud_squeeze(uint32_t base, uint32_t stride, uint32_t first, uint32_t count, float *k, float *anchor)
{
    float b[4];
    int rtw, rth;

    *k = 1.0f;
    *anchor = 0.0f;
    if (!hud_sprite(base, stride, first, count, b))
        return;
    target_size(&rtw, &rth);
    if (b[0] <= 0.5f && b[2] >= (float)rtw - 1.5f) {
        fvf_layout lo;
        uint32_t c = (st.vshader & 0x040) && layout_fvf(st.vshader, &lo) ? MEM32(base + first * stride + lo.diffuse_off)
                                                                       : 0xFFFFFFFFu;
        /* dark and visible: in play a full-screen black at alpha 0 (a fade
         * at rest) is drawn every frame, and took Edges off for good */
        bool dark = (c & 0xFF) < 0x40 && ((c >> 8) & 0xFF) < 0x40 && ((c >> 16) & 0xFF) < 0x40 && (c >> 24) >= 0x20;
        /* A backdrop (hud_backdrop_run) is textured or dark: an
         * untextured light one is a flash in play. */
        if (b[1] <= 0.5f && b[3] >= (float)rth - 1.5f && !hud_backdrop_frame && (st.tex[0] || dark)) {
            hud_backdrop_frame = true;
            snprintf(hud_menu_why, sizeof hud_menu_why, "a full-screen sprite, %u vertices, texture %08x, color %08x",
                     count, st.tex[0] ? MEM32(st.tex[0] + 4) : 0u, c);
        }
        /* as wide as the screen; over play, a textured one (panel art)
         * squeezed with the rest, a plain one (the pause veil, a fade)
         * left over the whole screen */
        if (!overlay_screen || !jsf_widescreen_active() || !st.tex[0])
            return;
        *k = jsf_widescreen_k();
        return;
    }
    if (!jsf_widescreen_active())
        return;                 /* a static menu, shown at 4:3 */
    *k = jsf_widescreen_k();
    /* over play: about the middle, all alike, but play's HUD where play had it */
    *anchor = piece_anchor(b, rtw, rth, true);
}

/* What became of a draw that looked like the cutscene bars, for the log:
 * each outcome when it differs from the last, at most 8 lines a run. */
static void bars_log(const char *what, uint32_t color, float a, float b)
{
    static const char *last;
    static int n;

    if ((last && strcmp(what, last) == 0) || n >= 8)
        return;
    last = what;
    n++;
    SDL_Log("widescreen: cutscene bars %s (color %08x, %.1f %.1f)", what, color, a, b);
}

/* Real-time cutscenes (an episode's opening, say): the game letterboxes
 * them with two black bars, 66 lines at the top and 74 at the bottom of
 * its 480 (episode 1's opening), one draw of two quads by the HUD routine,
 * untextured, over the whole width. The scene is drawn under them over the
 * whole frame (to its own texture, then stretched over 640x480), and the
 * band between them is about 2.45:1, so on a 21:9 screen the bars only
 * shrink a picture of the screen's own shape: there they are not drawn
 * (true: drop the draw). The thin strips at the very top and bottom (16
 * lines, 0x0006A0A8) are in every frame and stay. */
static bool cutscene_bars(uint32_t base, uint32_t stride, uint32_t first, uint32_t count)
{
    float q[2][4], b[4];    /* each quad's x0, y0, x1, y1 */
    int rtw, rth;

    if (count != 8 || !hud_sprite(base, stride, first, count, b))
        return false;
    target_size(&rtw, &rth);
    for (int k = 0; k < 2; k++) {
        for (uint32_t i = 0; i < 4; i++) {
            uint32_t v = base + (first + 4 * k + i) * stride;
            if ((st.vshader & 0x040) && (MEM32(v + 16) & 0x00FFFFFFu)) {
                bars_log("not black", MEM32(v + 16), 0, 0);
                return false;
            }
        }
        hud_sprite(base, stride, first + 4 * k, 4, q[k]);
        if (q[k][0] > 0.5f || q[k][2] < (float)rtw - 1.5f) {
            bars_log("not the whole width", 0, q[k][0], q[k][2]);
            return false;
        }
    }
    if (q[0][1] > q[1][1]) {            /* the top one first */
        memcpy(b, q[0], sizeof b);
        memcpy(q[0], q[1], sizeof b);
        memcpy(q[1], b, sizeof b);
    }
    if (q[0][1] <= 0.5f && q[0][3] < (float)rth / 3.0f && q[1][3] >= (float)rth - 0.5f &&
        q[1][1] > 2.0f * (float)rth / 3.0f) {
        bars_log("dropped", 0, q[0][3], q[1][1]);
        hud_bars_frame = true;          /* a cutscene: subtitles, no HUD for Edges to move */
        SDL_strlcpy(hud_menu_why, "the cutscene bars", sizeof hud_menu_why);
        return true;
    }
    bars_log("not two bars", 0, q[0][3], q[1][1]);
    return false;
}

/* The shared part of every draw: vertices [first, first+count) of stream
 * data at 'base', primitive order given by 'order' (n entries, relative to
 * first). */
static void submit_draw(uint32_t type, uint32_t base, uint32_t stride, uint32_t first, uint32_t count,
                        const uint32_t *order, uint32_t n)
{
    static jsf_vertex *vbuf;
    static uint32_t *ibuf, vcap, icap;
    jsf_draw d;
    bool pre;
    uint32_t ni;
    const jsf_vsh_program *gpu_p = NULL;    /* the program, when it runs on the GPU */
    static jsf_gpu_fvf gpu_f;
    bool fvf_on_gpu = false;                /* or the fixed-function vertices do */
    bool cpu_too = true;                    /* and the CPU makes the vertices as well */
    float hud_k, hud_at;                    /* a HUD sprite's squeeze, on a wider screen, and about where */
    flat_rec rec;                           /* a screen-space draw, for resqueeze_frame */
    bool flat2d = false;

    state_init();
    /* A 3D scene draws with the depth test on; the Flash menus' pieces
     * (perspective or not) with it off, and so do not count. */
    if (on_screen() && RS(RS_ZENABLE) &&
        ((st.vshader & 1) || ((st.vshader & 0x00E) != 0x004 && st.mat[TS_PROJECTION][11] != 0.0f)))
        scene_draws++;
    /* screen-space pieces: pretransformed or orthographic, depth test or
     * not (the briefing draws its with it on) */
    if (on_screen() && !(st.vshader & 1) &&
        ((st.vshader & 0x00E) == 0x004 || st.mat[TS_PROJECTION][11] == 0.0f)) {
        float b[4];
        fvf_layout lo;
        int rtw, rth;
        bool clear = false;
        flat_draws++;
        /* untextured and nearly transparent (a fade at rest): not covering
         * anything; a textured panel fading in counts from its first frame */
        if (!st.tex[0] && (st.vshader & 0x040) && layout_fvf(st.vshader, &lo))
            clear = (MEM32(base + first * stride + lo.diffuse_off) >> 24) < 0x20;
        target_size(&rtw, &rth);
        /* panels: a few quads (the star field's hundreds of points span the
         * screen and cover none of it) */
        if (!clear && count <= 32 && screen_box(base, stride, first, count, b)) {
            /* the cells whose middles the box covers */
            for (int r = 0; r < COVER_H; r++) {
                float cy = ((float)r + 0.5f) * (float)rth / COVER_H;
                if (cy < b[1] || cy > b[3])
                    continue;
                for (int c = 0; c < COVER_W; c++) {
                    float cx = ((float)c + 0.5f) * (float)rtw / COVER_W;
                    if (cx >= b[0] && cx <= b[2])
                        cover_cells[r] |= 1u << c;
                }
            }
        }
    }
    /* A target marker's piece, or not (hud_marker_draw): the HUD's models
     * are placed by their world translation, in the screen's pixels; a
     * marker's at a place the game moves it to every frame
     * (jsf_widescreen_marker_place). Pretransformed 2D (menus) is not. */
    hud_marker_draw = false;
    hud_marker_arrow = NAN;
    if (on_screen() && jsf_widescreen_active() && hud_ortho()) {
        float wx = st.mat[TS_WORLD][12], wy = st.mat[TS_WORLD][13], wz = st.mat[TS_WORLD][14];
        hud_marker_draw = jsf_widescreen_marker_place(wx, wy, wz);
        hud_marker_arrow = NAN;
        {
            float ax;
            if (hud_marker_draw && jsf_widescreen_arrow_place(wx, wy, wz, &ax)) {
                int rtw, rth;
                target_size(&rtw, &rth);
                /* by the left or right border (corners too): against that
                 * side of the wide screen, as the 4:3 picture had it against
                 * its own; along the top or bottom, where its x is on the
                 * wide screen. All the arrow's pieces alike, by its widget.
                 * Placed by its x everywhere, it stood a tenth of the screen
                 * in from the sides, more in the corners (owner's report). */
                hud_marker_arrow = ax < 0.15f * (float)rtw ? -1.0f : ax > 0.85f * (float)rtw ? 1.0f
                                 : 2.0f * ax / (float)rtw - 1.0f;
            }
        }
        if (jsf_gfx_capturing()) {
            float b[4];
            if (screen_box(base, stride, first, count, b))
            {
                char nearest[256];
                jsf_widescreen_marker_nearest(wx, wy, wz, nearest, sizeof nearest);
                if (screen_box(base, stride, first, count, b))
                    SDL_Log("capture: hud %.0f-%.0f %.0f-%.0f, texture %08x, at %.2f,%.2f,%.2f: %s; %s", b[0], b[2],
                            b[1], b[3], st.tex[0] ? MEM32(st.tex[0] + 4) : 0u, wx, wy, wz,
                            hud_marker_draw ? "a marker's" : "not a marker's", nearest);
            }
        }
    }
    if (nhud_boxes < MAX_HUD_BOXES && !(st.vshader & 1) && (st.vshader & 0x00E) != 0x004 && hud_ortho()) {
        /* a HUD piece (not a full-width backdrop), for 3D drawn inside it */
        float b[4];
        int rtw, rth;
        target_size(&rtw, &rth);
        if (hud_sprite(base, stride, first, count, b) && (b[0] > 0.5f || b[2] < (float)rtw - 1.5f) &&
            b[2] - b[0] >= 16.0f && b[3] - b[1] >= 16.0f) {
            memcpy(hud_boxes[nhud_boxes].b, b, sizeof b);
            /* in a panel, the panel's side (hud_viewport) */
            hud_boxes[nhud_boxes].anchor = in_big_piece(b, -1.0f) ? -1.0f : in_big_piece(b, 1.0f) ? 1.0f
                                         : piece_anchor(b, rtw, rth, false);
            nhud_boxes++;
        }
    }
    /* Screen-space triangles (pretransformed) that cover none of the
     * game's pixels: the hardware fills a pixel whose center -- at whole
     * coordinates, as Direct3D 8 places them -- is inside, and nothing
     * else. The menus' Flash shapes leave slivers a fifth of a pixel tall
     * (a green one at 467-470, 404.4-404.6 on the main menu): never seen on
     * the console, they showed at a higher render scale. Not lines: a line
     * between two rows is drawn. */
    if (type >= 5 && type <= 10 && !(st.vshader & 1) && (st.vshader & 0x00E) == 0x004 && count <= 64) {
        float b[4];
        if (screen_box(base, stride, first, count, b) && (ceilf(b[1]) >= b[3] || ceilf(b[0]) >= b[2])) {
            static int logged;
            if (logged++ < 4)
                SDL_Log("d3d: screen-space triangles covering no pixel left out (%.2f,%.2f - %.2f,%.2f)", b[0], b[1],
                        b[2], b[3]);
            return;
        }
    }
    if (cutscene_bars(base, stride, first, count))
        return;
    hud_squeeze(base, stride, first, count, &hud_k, &hud_at);
    if (type != 1 && on_screen() && screen_box(base, stride, first, count, rec.b)) {
        int rtw, rth;
        target_size(&rtw, &rth);
        flat2d = true;
        rec.full = rec.b[0] <= 0.5f && rec.b[2] >= (float)rtw - 1.5f;
        rec.tex = st.tex[0] != 0;
        rec.tex0 = st.tex[0];
        rec.marker = hud_marker_draw;
        rec.arrow = hud_marker_arrow;
        rec.k = hud_k;
        rec.at = hud_at;
    }
    if (count > vcap) {
        vcap = count * 2;
        vbuf = SDL_realloc(vbuf, vcap * sizeof *vbuf);
    }
    if (n * 6 > icap) {
        icap = n * 6;
        ibuf = SDL_realloc(ibuf, icap * sizeof *ibuf);
    }
    if (st.vshader & 1) {
        jsf_vsh_program *p = find_program(st.vshader);
        if (!p) {
            static int warned;
            if (!warned++)
                SDL_Log("d3d: vertex shader 0x%08x was never created through CreateVertexShader", st.vshader);
            draws_dropped++;
            return;
        }
        {
            Uint64 t = SDL_GetTicksNS();
            if (use_gpu_vsh(p)) {
                gpu_p = p;
                /* A capture keeps the CPU's vertices too, to log and to
                 * draw the frame both ways (JSF_CAPTURE_CPUVSH); so does a
                 * program whose own shader's pipelines are still being
                 * made, drawn from them meanwhile (renderer.c, settled).
                 * A point list is drawn on the GPU alone (its squares are
                 * made there; the CPU's vertices are points): its draws
                 * wait for its pipelines instead. */
                cpu_too = jsf_gfx_capturing() || (type != 1 && jsf_gfx_vsh_needs_cpu(p->gpu_program));
            }
            if (cpu_too)
                fetch_vsh(p, base, stride, first, count, vbuf);
            perf_ns[PERF_VSH] += SDL_GetTicksNS() - t;
            {   /* Why the CPU ran vertex programs, every 5 s (the battery
                 * and the game thread's time: only some of it is needed) */
                static uint64_t why[5], last;
                if (cpu_too)
                    why[type == 1 ? 0 : p->writes_constants ? 1 : !gpu_p ? 2
                        : jsf_gfx_capturing() ? 3 : 4] += count;
                if (jsf_gfx_frame_count() >= last + 300) {
                    last = jsf_gfx_frame_count();
                    if (why[0] + why[1] + why[2] + why[3] + why[4])
                        SDL_Log("d3d: vertex-program vertices made on the CPU in 300 frames: %llu point lists, "
                                "%llu programs that write constants, %llu with the GPU's off or unable, "
                                "%llu for a capture, %llu while their own pipeline is made (or one of them)",
                                (unsigned long long)why[0], (unsigned long long)why[1], (unsigned long long)why[2],
                                (unsigned long long)why[3], (unsigned long long)why[4]);
                    SDL_memset(why, 0, sizeof why);
                }
            }
        }
        pre = false;
        {   /* How many program draws also have a pixel shader (not drawn yet). */
            static uint32_t draws, with_ps;
            static uint64_t last;
            draws++;
            with_ps += st.pshader != 0;
            if (jsf_gfx_frame_count() >= last + 300) {
                SDL_Log("d3d: %u vertex-program draws, %u with a pixel shader", draws, with_ps);
                draws = with_ps = 0;
                last = jsf_gfx_frame_count();
            }
        }
    } else if (type != 1 && hud_k == 1.0f && !flat2d && jsf_settings_get()->gpu_fixed &&
               !jsf_gfx_vertex_shader_failed(true) &&
               fvf_on_gpu_job(base, stride, first, count, &gpu_f)) {
        fvf_on_gpu = true;
        pre = (gpu_f.u.layout0[2] & JSF_FVF_PRE) != 0;
        cpu_too = jsf_gfx_capturing();
        if (cpu_too)
            timed_fvf(st.vshader, base, stride, first, count, vbuf, &pre);
    } else if (!timed_fvf(st.vshader, base, stride, first, count, vbuf, &pre)) {
        static int warned;
        if (!warned++)
            SDL_Log("d3d: FVF 0x%x not handled", st.vshader);
        draws_dropped++;
        return;
    } else if (hud_k != 1.0f) {
        for (uint32_t i = 0; i < count; i++) {  /* clip space: the middle 0, the edges -w and w */
            float at = hud_at * vbuf[i].pos[3];
            vbuf[i].pos[0] = at + (vbuf[i].pos[0] - at) * hud_k;
        }
    }
    fill_draw_state(&d, pre);
    if (d.caller[0] == 0u /* Orta's movie draw; not found in Jedi Starfighter */ && pre && count >= 2 && stride >= 8)
        mark_movie(st.vshader, base, stride, first, count);
    {   /* JSF_CAPTURE=frame: the render-state table around fog, once. */
        static long long cap = -2;
        if (cap == -2)
            cap = getenv("JSF_CAPTURE") ? atoll(getenv("JSF_CAPTURE")) : -1;
        if (cap >= 0 && jsf_gfx_frame_count() == (uint64_t)cap) {
            cap = -1;
            for (int r = 76; r < 124; r += 8)
                SDL_Log("capture: RS[%d..] %08x %08x %08x %08x %08x %08x %08x %08x", r, RS(r), RS(r + 1),
                        RS(r + 2), RS(r + 3), RS(r + 4), RS(r + 5), RS(r + 6), RS(r + 7));
        }
    }
    {   /* JSF_PS_DEBUG=frame: describe the pixel-shader draws of that frame. */
        static long dbg = -2;
        if (dbg == -2) {
            const char *e = getenv("JSF_PS_DEBUG");
            dbg = e ? atol(e) : -1;
        }
        if (dbg >= 0 && (long)jsf_gfx_frame_count() == dbg && st.pshader && cpu_too) {
            SDL_Log("ps draw: ps 0x%08x vs 0x%08x %u verts; v0 diffuse %08x spec %08x",
                    st.pshader, st.vshader, count, vbuf[0].diffuse, vbuf[0].specular);
            for (int s = 0; s < 4; s++) {
                jsf_xtex_info ti;
                jsf_xtex_describe(d.tex[s].format_word, d.tex[s].size_word, &ti);
                if (d.tex[s].data && ti.known && ti.width <= 1024 && ti.height <= 1024) {
                    /* Save the decoded texture as ps_tex_<address>.bmp. */
                    uint8_t *rgba = SDL_malloc((size_t)ti.width * ti.height * 4);
                    if (rgba) {
                        char name[64];
                        SDL_Surface *sf;
                        jsf_xtex_decode(&ti, (const uint8_t *)XBOX_PTR(d.tex[s].data | 0x80000000u), rgba);
                        sf = SDL_CreateSurfaceFrom((int)ti.width, (int)ti.height, SDL_PIXELFORMAT_RGBA32,
                                                   rgba, (int)ti.width * 4);
                        snprintf(name, sizeof name, "ps_tex_%08x.bmp", d.tex[s].data);
                        if (sf) { SDL_SaveBMP(sf, name); SDL_DestroySurface(sf); }
                        SDL_free(rgba);
                    }
                }
                SDL_Log("  T%d: data %08x %s %ux%u pitch %u scale %g,%g tc %g,%g,%g,%g "
                        "c0 %.2f,%.2f,%.2f,%.2f c1 %.2f,%.2f,%.2f,%.2f",
                        s, d.tex[s].data, d.tex[s].data ? jsf_xtex_format_name(ti.format) : "-",
                        ti.width, ti.height, ti.pitch, d.ff.tc_scale[s][0], d.ff.tc_scale[s][1],
                        vbuf[0].tc[s][0], vbuf[0].tc[s][1], vbuf[0].tc[s][2], vbuf[0].tc[s][3],
                        d.ff.ps_c0[s][0], d.ff.ps_c0[s][1], d.ff.ps_c0[s][2], d.ff.ps_c0[s][3],
                        d.ff.ps_c1[s][0], d.ff.ps_c1[s][1], d.ff.ps_c1[s][2], d.ff.ps_c1[s][3]);
            }
        }
    }
    if (type == 1 && gpu_p && !cpu_too) {
        /* A point list's squares made by the vertex shader: four vertices
         * a point, numbered point * 4 + corner (shaders/vsh.vert). The
         * CPU ran each particle's program and made its square (20-120
         * thousand vertices a second in Orta's episode 1 on the RP6). */
        static uint32_t *qi, qcap;
        jsf_gpu_vsh g;
        if (n > qcap) {
            qcap = n * 2;
            qi = SDL_realloc(qi, qcap * 6 * sizeof *qi);
        }
        for (uint32_t i = 0; i < n; i++) {
            uint32_t v = order[i] << 2;
            qi[i * 6 + 0] = v;     qi[i * 6 + 1] = v | 1; qi[i * 6 + 2] = v | 2;
            qi[i * 6 + 3] = v | 1; qi[i * 6 + 4] = v | 3; qi[i * 6 + 5] = v | 2;
        }
        vsh_gpu_job(gpu_p, base, stride, first, count, &g);
        g.points = RS(RS_POINTSPRITEENABLE) ? 2 : 1;
        g.point_min = lf(RS(RS_POINTSIZE_MIN));
        g.point_max = lf(RS(RS_POINTSIZE_MAX));
        g.point_vp[0] = d.viewport[2] > 0.0f ? d.viewport[2] : 1.0f;
        g.point_vp[1] = d.viewport[3] > 0.0f ? d.viewport[3] : 1.0f;
        d.ps.topology = 0;
        d.ps.cull = 0;
        jsf_gfx_draw_vsh(&d, &g, count * 4, qi, n * 6, NULL);
        draws_drawn++;
        return;
    }
    if (type == 1) {
        draw_points(&d, vbuf, order, n);
        return;
    }
    ni = build_indices(type, order, n, ibuf, &d.ps.topology);
    if (gpu_p) {
        jsf_gpu_vsh g;
        vsh_gpu_job(gpu_p, base, stride, first, count, &g);
        jsf_gfx_draw_vsh(&d, &g, count, ibuf, ni, cpu_too ? vbuf : NULL);
    } else if (fvf_on_gpu) {
        if (!jsf_gfx_draw_fvf(&d, &gpu_f, count, ibuf, ni, cpu_too ? vbuf : NULL)) {
            if (!cpu_too)
                timed_fvf(st.vshader, base, stride, first, count, vbuf, &pre);
            jsf_gfx_set_draw_source((const void *)XBOX_PTR(base + first * stride));
            jsf_gfx_draw(&d, vbuf, count, ibuf, ni);
        }
    } else {
        /* The game's vertex data, so interpolation can find this draw in
         * the next frame. */
        jsf_gfx_set_draw_source((const void *)XBOX_PTR(base + first * stride));
        rec.v0 = jsf_gfx_vertex_mark();
        jsf_gfx_draw(&d, vbuf, count, ibuf, ni);
        rec.nv = jsf_gfx_vertex_mark() - rec.v0;
        if (flat2d && rec.nv == count) {
            if (nflat_recs == cap_flat_recs) {
                cap_flat_recs = cap_flat_recs ? cap_flat_recs * 2 : 256;
                flat_recs = SDL_realloc(flat_recs, cap_flat_recs * sizeof *flat_recs);
            }
            flat_recs[nflat_recs++] = rec;
        }
    }
    draws_drawn++;
}

/* After a draw: the normal of its last vertex, if it streamed one, is what
 * the hardware now holds (see latched_normal). */
static void latch_normal(uint32_t base, uint32_t stride, uint32_t first, const uint32_t *order, uint32_t n)
{
    uint32_t vi = first + order[n - 1];

    if (st.vshader & 1) {
        const jsf_vsh_program *p = find_program(st.vshader);
        const jsf_vsh_input *in = p ? &p->input[2] : NULL;
        uint32_t s, sb, ss;
        float v[4];
        if (!in || !in->present)
            return;
        s = in->stream & 15;
        sb = s ? (st.vbs[s] ? MEM32(st.vbs[s] + 4) | 0x80000000u : 0) : base;
        ss = s ? st.strides[s] : stride;
        if (!sb)
            return;
        jsf_vsh_fetch(in->type, (const uint8_t *)XBOX_PTR(sb + vi * ss + in->offset), v);
        memcpy(latched_normal, v, sizeof latched_normal);
    } else {
        fvf_layout l;
        if (!layout_fvf(st.vshader, &l) || !l.has_normal)
            return;
        if (!stride)
            stride = l.size;
        for (int c = 0; c < 3; c++)
            latched_normal[c] = f32(base + vi * stride + l.normal_off + 4 * c);
    }
}

/* A declaration-only shader's attributes, from their streams, packed into
 * one FVF vertex each in guest memory, vertices [first, first + count) at
 * 0.. Stream 0 is the draw's own (a user-pointer draw passes it). Returns
 * the copy's address, or 0. */
static uint32_t gather_decl(const decl_shader *d, uint32_t base, uint32_t stride, uint32_t first,
                            uint32_t count)
{
    static uint32_t buf, cap;
    uint32_t sbase[16], sstride[16], need = d->size * count;

    if (need > cap) {
        uint32_t n = need * 2 > 0x10000u ? need * 2 : 0x10000u;
        uint32_t b = xbox_HeapAlloc(n, 16);
        if (!b)
            return 0;
        if (buf)
            xbox_HeapFree(buf);
        buf = b;
        cap = n;
    }
    for (int s = 0; s < 16; s++) {
        sbase[s] = st.vbs[s] ? MEM32(st.vbs[s] + 4) | 0x80000000u : 0;
        sstride[s] = st.strides[s];
    }
    sbase[0] = base;
    sstride[0] = stride;
    for (int k = 0; k < d->nattr; k++)
        if (!sbase[d->attr[k].stream])
            return 0;
    for (uint32_t v = 0; v < count; v++) {
        uint8_t *out = (uint8_t *)XBOX_PTR(buf + v * d->size);
        for (int k = 0; k < d->nattr; k++) {
            uint32_t s = d->attr[k].stream;
            memcpy(out + d->attr[k].dst, (const void *)XBOX_PTR(sbase[s] + (first + v) * sstride[s] + d->attr[k].src),
                   d->attr[k].bytes);
        }
    }
    return buf;
}

static void submit(uint32_t type, uint32_t base, uint32_t stride, uint32_t first, uint32_t count,
                   const uint32_t *order, uint32_t n)
{
    Uint64 t = SDL_GetTicksNS();
    if (cur_decl && count) {
        uint32_t g = gather_decl(cur_decl, base, stride, first, count);
        if (!g) {
            draws_dropped++;
            return;
        }
        base = g;
        stride = cur_decl->size;
        first = 0;
    }
    submit_draw(type, base, stride, first, count, order, n);
    if (n)
        latch_normal(base, stride, first, order, n);
    perf_ns[PERF_DRAWS] += SDL_GetTicksNS() - t;
}

static uint32_t *sequential(uint32_t n)
{
    static uint32_t *seq, cap;
    if (n > cap) {
        cap = n * 2;
        seq = SDL_realloc(seq, cap * sizeof *seq);
        for (uint32_t i = 0; i < cap; i++)
            seq[i] = i;
    }
    return seq;
}

static uint32_t vb_data(void)
{
    /* CPU view of a resource: Data | 0x80000000, as D3D itself computes it. */
    return st.vb ? MEM32(st.vb + 4) | 0x80000000u : 0;
}

/* D3DDevice_DrawVertices(PrimitiveType, StartVertex, VertexCount) */
void sub_00229120(void)
{
    draws_called++;
    uint32_t type = MEM32(g_esp + 4), start = MEM32(g_esp + 8), n = MEM32(g_esp + 12);
    if (vb_data() && n)
        submit(type, vb_data(), st.stride, start, n, sequential(n), n);
    g_esp += 4 + 12;
}

/* The smallest and largest of n 16-bit indices: eight at a time with SSE2
 * (signed 16-bit min/max on values offset by 0x8000), the rest one by one. */
static void index_range(const uint16_t *idx, uint32_t n, uint32_t *lo, uint32_t *hi)
{
    uint32_t i = 0, l = 0xFFFF, h = 0;
#ifdef HAVE_SSE2
    if (n >= 16) {
        const __m128i bias = _mm_set1_epi16((short)0x8000);
        __m128i vl = _mm_set1_epi16(0x7FFF), vh = _mm_set1_epi16((short)0x8000);
        uint16_t a[8], b[8];
        for (; i + 8 <= n; i += 8) {
            __m128i v = _mm_xor_si128(_mm_loadu_si128((const __m128i *)(idx + i)), bias);
            vl = _mm_min_epi16(vl, v);
            vh = _mm_max_epi16(vh, v);
        }
        _mm_storeu_si128((__m128i *)a, _mm_xor_si128(vl, bias));
        _mm_storeu_si128((__m128i *)b, _mm_xor_si128(vh, bias));
        for (int k = 0; k < 8; k++) {
            l = a[k] < l ? a[k] : l;
            h = b[k] > h ? b[k] : h;
        }
    }
#endif
    for (; i < n; i++) {
        l = idx[i] < l ? idx[i] : l;
        h = idx[i] > h ? idx[i] : h;
    }
    *lo = l;
    *hi = h;
}

/* D3DDevice_DrawIndexedVertices(PrimitiveType, VertexCount, pIndexData):
 * 16-bit indices, offset by SetIndices' BaseVertexIndex. */
void sub_002291C0(void)
{
    draws_called++;
    uint32_t type = MEM32(g_esp + 4), n = MEM32(g_esp + 8), pidx = MEM32(g_esp + 12);
    static uint32_t *order, cap;
    uint32_t lo = 0xFFFFFFFFu, hi = 0;

    if (vb_data() && n && pidx) {
        /* Through a plain pointer, not MEM16 (volatile), so these loops
         * vectorize: this was one of the larger costs on the game thread. */
        const uint16_t *idx = (const uint16_t *)XBOX_PTR(pidx);
        uint32_t base = st.base_vertex, ilo = 0xFFFF, ihi = 0;
        if (n > cap) {
            cap = n * 2;
            order = SDL_realloc(order, cap * sizeof *order);
        }
        index_range(idx, n, &ilo, &ihi);
        lo = ilo + base;
        hi = ihi + base;
        for (uint32_t i = 0; i < n; i++)
            order[i] = (uint32_t)idx[i] - ilo;
        submit(type, vb_data(), st.stride, lo, hi - lo + 1, order, n);
    }
    g_esp += 4 + 12;
}

/* D3DDevice_DrawVerticesUP(PrimitiveType, VertexCount, pVertexStreamZeroData,
 * VertexStreamZeroStride) */
void sub_00228FC0(void)
{
    draws_called++;
    uint32_t type = MEM32(g_esp + 4), n = MEM32(g_esp + 8), data = MEM32(g_esp + 12), stride = MEM32(g_esp + 16);
    if (data && n)
        submit(type, data, stride, 0, n, sequential(n), n);
    g_esp += 4 + 16;
}

#if 0   /* not found in Jedi Starfighter's XBE yet: the address is Orta's */
/* D3DDevice_DrawIndexedVerticesUP(PrimitiveType, VertexCount, pIndexData,
 * pVertexStreamZeroData, VertexStreamZeroStride) */
void orta_sub_002AF170(void)
{
    draws_called++;
    uint32_t type = MEM32(g_esp + 4), n = MEM32(g_esp + 8), pidx = MEM32(g_esp + 12);
    uint32_t data = MEM32(g_esp + 16), stride = MEM32(g_esp + 20);
    static uint32_t *order, cap;
    uint32_t hi = 0;

    if (data && n && pidx) {
        if (n > cap) {
            cap = n * 2;
            order = SDL_realloc(order, cap * sizeof *order);
        }
        for (uint32_t i = 0; i < n; i++) {
            order[i] = MEM16(pidx + 2 * i);
            if (order[i] > hi) hi = order[i];
        }
        submit(type, data, stride, 0, hi + 1, order, n);
    }
    g_esp += 4 + 20;
}

/* D3DDevice_SetGammaRamp(Flags, pRamp): BYTE red[256], green[256],
 * blue[256]. JSRF faded its logos with it. */
extern void orta_sub_002AD9E0_gen(void);
void orta_sub_002AD9E0(void)
{
    uint8_t ramp[768];
    WRAP_BEGIN(2);
    if (a[1]) {
        for (uint32_t i = 0; i < 768; i++)
            ramp[i] = MEM8(a[1] + i);
        jsf_gfx_set_gamma(ramp);
    }
    orta_sub_002AD9E0_gen();
}

#endif

/* ── Immediate mode: Begin / SetVertexData* / End ────────────────────────
 * JSRF drew its fades and message boxes this way. Attributes are latched
 * per register (D3DVSDE_*); writing the position emits a vertex with the
 * latched attributes, as on the hardware. Positions are interpreted by the
 * current FVF: screen space (XYZRHW) or transformed by the matrices. */

enum { VDE_POSITION = 0, VDE_NORMAL = 2, VDE_DIFFUSE = 3, VDE_SPECULAR = 4, VDE_TEXCOORD0 = 9 };

static struct {
    bool       active;
    uint32_t   type;
    float      diffuse[4], specular[4], tc[4][4];
    jsf_vertex *v;
    uint32_t   n, cap;
} imm;

static void imm_emit(float x, float y, float z, float w)
{
    jsf_vertex *o;
    int rtw, rth;

    if (imm.n == imm.cap) {
        imm.cap = imm.cap ? imm.cap * 2 : 64;
        imm.v = SDL_realloc(imm.v, imm.cap * sizeof *imm.v);
    }
    o = &imm.v[imm.n++];
    memset(o, 0, sizeof *o);
    target_size(&rtw, &rth);
    if ((st.vshader & 0x00E) == 0x004) {
        float iw = w != 0.0f ? 1.0f / w : 1.0f;     /* w carries rhw */
        o->pos[0] = (x / (float)rtw * 2.0f - 1.0f) * iw;
        o->pos[1] = (1.0f - y / (float)rth * 2.0f) * iw;
        o->pos[2] = z * iw;
        o->pos[3] = iw;
    } else {
        float wv[16], wvp[16];
        mat_mul(st.mat[TS_WORLD], st.mat[TS_VIEW], wv);
        mat_mul(wv, projection(), wvp);
        for (int c = 0; c < 4; c++)
            o->pos[c] = x * wvp[c] + y * wvp[4 + c] + z * wvp[8 + c] + w * wvp[12 + c];
    }
    o->diffuse = pack_color(imm.diffuse);
    o->specular = pack_color(imm.specular);
    o->fog = 1.0f;
    o->psize = point_size(lf(RS(RS_POINTSIZE)), 0.0f, false);
    for (int s = 0; s < 4; s++) {
        uint32_t set = TS(s, TSS_TEXCOORDINDEX) & 0xFFFF;
        if (set < 4)
            memcpy(o->tc[s], imm.tc[set], sizeof o->tc[s]);
    }
}

static void imm_set(uint32_t reg, float a, float b, float c, float d)
{
    float v[4] = { a, b, c, d };

    if (reg == VDE_POSITION || reg == 0xFFFFFFFFu)
        imm_emit(a, b, c, d);
    else if (reg == VDE_NORMAL)
        memcpy(latched_normal, v, sizeof latched_normal);
    else if (reg == VDE_DIFFUSE)
        memcpy(imm.diffuse, v, sizeof v);
    else if (reg == VDE_SPECULAR)
        memcpy(imm.specular, v, sizeof v);
    else if (reg >= VDE_TEXCOORD0 && reg < VDE_TEXCOORD0 + 4)
        memcpy(imm.tc[reg - VDE_TEXCOORD0], v, sizeof v);
}

#if 0   /* Begin/SetVertexData/End: not found in Jedi Starfighter's XBE yet; Orta's addresses */
/* D3DDevice_Begin(PrimitiveType) */
void orta_sub_002AF660(void)
{
    state_init();
    imm.active = true;
    imm.type = MEM32(g_esp + 4);
    imm.n = 0;
    imm.diffuse[0] = imm.diffuse[1] = imm.diffuse[2] = imm.diffuse[3] = 1.0f;
    memset(imm.specular, 0, sizeof imm.specular);
    memset(imm.tc, 0, sizeof imm.tc);
    g_esp += 4 + 4;
}

/* D3DDevice_SetVertexData2f(Register, a, b) */
void orta_sub_002AF5C0(void)
{
    imm_set(MEM32(g_esp + 4), f32(g_esp + 8), f32(g_esp + 12), 0.0f, 1.0f);
    g_esp += 4 + 12;
}

/* D3DDevice_SetVertexData4f(Register, a, b, c, d) */
void orta_sub_002AF600(void)
{
    imm_set(MEM32(g_esp + 4), f32(g_esp + 8), f32(g_esp + 12), f32(g_esp + 16), f32(g_esp + 20));
    g_esp += 4 + 20;
}

/* D3DDevice_End() */
void orta_sub_002AF6A0(void)
{
    draws_called++;
    if (imm.active && imm.n) {
        static uint32_t *ibuf, icap;
        jsf_draw d;
        if (imm.n * 6 > icap) {
            icap = imm.n * 6;
            ibuf = SDL_realloc(ibuf, icap * sizeof *ibuf);
        }
        fill_draw_state(&d, (st.vshader & 0x00E) == 0x004);
        if (imm.type == 1)
            draw_points(&d, imm.v, sequential(imm.n), imm.n);
        else
            jsf_gfx_draw(&d, imm.v, imm.n,
                         ibuf, build_indices(imm.type, sequential(imm.n), imm.n, ibuf, &d.ps.topology));
    }
    imm.active = false;
    g_esp += 4;
}
#endif

/* ── Warm reboot (src/guest/guest.c) ──────────────────────────────────────
 * The title boots again in place: everything here that remembers a guest
 * address or the library's state goes back to how it was at start-up.
 * Vertex programs are kept by handle, which a new boot hands out again:
 * they are dropped. */
void jsf_d3d_reboot(void)
{
    vblank_data = 0;
    memset(backbuffers, 0, sizeof backbuffers);
    nbackbuffers = 0;
    memset(&cur_rt, 0, sizeof cur_rt);
    cur_zformat = 0;
    memset(vconst, 0, sizeof vconst);
    memset(decl_shaders, 0, sizeof decl_shaders);
    cur_decl = NULL;
    for (int i = 0; i < MAX_PROGRAMS; i++) {
        SDL_free(programs[i].prog);
        programs[i].prog = NULL;
        programs[i].handle = 0;
    }
    memset(psconst, 0, sizeof psconst);
    memset(psconst_set, 0, sizeof psconst_set);
    memset(latched_normal, 0, sizeof latched_normal);
    memset(&st, 0, sizeof st);
    for (int i = 0; i < TS_COUNT; i++)
        ident(st.mat[i]);
}
