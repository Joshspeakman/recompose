/**
 * D3D8 Compatibility Device Implementation
 *
 * Implements the Xbox D3D8 IDirect3DDevice8 interface on the host GPU
 * through rhi.h. The game's translated code calls D3D8 methods through COM
 * vtables; this layer keeps the D3D8 state, owns the scene target, the
 * device depth buffer and the UP rings, and draws through whichever rhi.h
 * backend is in use (D3D11 on Windows; Vulkan is the portable one).
 *
 * Architecture:
 * - The backend creates the device and swap chain (rhi_device_create)
 * - Render state tracking: D3D8 states mapped to rhi.h state objects
 * - Texture/buffer management: D3D8 resource handles wrap rhi.h objects
 * - Fixed-function pipeline: emulated with generated HLSL shaders (the
 *   Xbox D3D8 pipeline is configurable but not fully programmable)
 */

#include "d3d8_internal.h"
#include "d3d8_display.h"
#include "d3d8_fvf.h"         /* d3d8_fvf_transformed: draw_extent */
#include "recomp_config.h"   /* RECOMP_VRR */
#include "d3d8_vsh.h"        /* d3d8_vsh_get_slot: the soften pass */
#include <math.h>            /* fabsf: the soften pass */
#include <stdio.h>
#include <string.h>
/* malloc: without <stdlib.h> its pointer is truncated to int. */
#include <stdlib.h>

/* ================================================================
 * Internal device state
 * ================================================================ */

/* Maximum tracked render states, texture stages, and transforms */
#define MAX_RENDER_STATES    256
#define MAX_TEXTURE_STAGES   4
#define MAX_TSS_STATES       32
#define MAX_TRANSFORMS       512
#define MAX_LIGHTS           8

typedef struct D3D8DeviceState {

    /* The device's own depth buffer and a view of it */
    RhiImage               *depth_image;
    RhiView                *depth_view;

    /* Window */
    HWND                    hwnd;
    /* The size the scene is rendered at. Everything downstream -- the
     * device depth buffer, the default viewport, what clip space maps
     * onto -- follows these, so raising them is the whole of
     * supersampling. */
    UINT                    width;
    UINT                    height;
    /* The swap chain's own size, which is what the guest asked to present
     * at. Equal to width/height while nothing is scaled, and then the
     * scene target is the back buffer itself and no resolve runs. */
    UINT                    present_width;
    UINT                    present_height;
    /* The swap chain's real size, which follows the window. Separate from
     * present_width/height because that is the guest's presentation size
     * and must not move when someone drags a corner: the scene is still
     * rendered for a 640x480 guest, and only where it lands changes. */
    UINT                    swap_width;
    UINT                    swap_height;
    RhiImage                 *rhi_scene_image;  /* what every draw goes to */
    RhiView                  *rhi_scene_srv;    /* the finished frame, to read */
    RhiView                  *rhi_default_rtv;  /* "the back buffer" to a title */
    D3DFORMAT               backbuffer_format;

    /* State tracking */
    DWORD                   render_states[MAX_RENDER_STATES];
    DWORD                   tss[MAX_TEXTURE_STAGES][MAX_TSS_STATES];
    D3DMATRIX               transforms[MAX_TRANSFORMS];
    D3DVIEWPORT8            viewport;
    D3DMATERIAL8            material;
    D3DLIGHT8               lights[MAX_LIGHTS];
    BOOL                    light_enable[MAX_LIGHTS];

    /* Current shader/FVF */
    DWORD                   vertex_shader;
    DWORD                   pixel_shader;

    /* Scene state */
    BOOL                    in_scene;

    /* Reference count */
    LONG                    ref_count;
} D3D8DeviceState;

/* Global device instance (Xbox has a single D3D device) */
static D3D8DeviceState g_device_state;
static IDirect3DDevice8 g_device;
static BOOL g_device_initialized = FALSE;

/* Current resource bindings */
static IDirect3DVertexBuffer8 *g_cur_vb = NULL;
static UINT                    g_cur_vb_stride = 0;
static IDirect3DIndexBuffer8  *g_cur_ib = NULL;
static UINT                    g_cur_ib_base_vertex = 0;
static IDirect3DBaseTexture8  *g_cur_textures[4] = { NULL };

/* Bound offscreen render target / depth stencil (NULL = default) */
static D3D8Surface *g_cur_rt = NULL;

/* A target the screen's width and nearly its height: the title's own
 * picture of the frame, drawn to the screen afterwards. 90% of the height,
 * because a title may render its scene a few lines short and scale it --
 * Pro Evolution Soccer 5 draws a match into 640x448 for a 640x480 screen. */
static BOOL scene_sized(UINT w, UINT h)
{
    UINT gw = d3d8_GetGuestWidth(), gh = d3d8_GetGuestHeight();

    return gw && gh && w >= gw && (unsigned long long)h * 10u >= (unsigned long long)gh * 9u;
}

/* Whether draws go to the screen rather than a texture the title renders
 * into: the device's own back buffer, or a scene-sized target (above),
 * which is what reaches the screen. Hor+ and the camera zoom go by this. A
 * title that renders its match into a texture and composites it was left
 * with an unwidened picture in a squeezed 4:3 box; a shadow map or a
 * reflection is smaller than the screen and still is not widened. */
BOOL d3d8_target_is_screen(void)
{
    return g_cur_rt == NULL || scene_sized(g_cur_rt->width, g_cur_rt->height);
}
static D3D8Surface *g_cur_ds = NULL;
/* The device's own depth buffer as a surface object, so SetRenderTarget can
 * name it: a NULL depth surface means no depth, as in D3D8. */
static D3D8Surface *g_auto_ds = NULL;

/* Palettized texture palettes (256 ARGB entries per stage) */
#define D3D8_PALETTE_ENTRIES 256
static DWORD g_palettes[D3D8_MAX_PALETTES][D3D8_PALETTE_ENTRIES];
static BOOL  g_palettes_initialized = FALSE;

static void d3d8_palettes_init(void)
{
    int p, i;
    if (g_palettes_initialized) return;
    for (p = 0; p < D3D8_MAX_PALETTES; p++)
        for (i = 0; i < D3D8_PALETTE_ENTRIES; i++)
            g_palettes[p][i] = 0xFF000000u | ((DWORD)i * 0x010101u); /* gray ramp */
    g_palettes_initialized = TRUE;
}

void d3d8_SetPalette(DWORD stage, const DWORD *entries)
{
    d3d8_palettes_init();
    if (stage >= D3D8_MAX_PALETTES) return;
    if (entries)
        memcpy(g_palettes[stage], entries, sizeof(g_palettes[stage]));
    else {
        for (int i = 0; i < D3D8_PALETTE_ENTRIES; i++)
            g_palettes[stage][i] = 0xFF000000u | ((DWORD)i * 0x010101u);
    }
}

const DWORD *d3d8_GetPalette(DWORD stage)
{
    d3d8_palettes_init();
    return (stage < D3D8_MAX_PALETTES) ? g_palettes[stage] : g_palettes[0];
}

/* Forward declarations */
static const IDirect3DDevice8Vtbl g_device_vtbl;
static void up_ring_shutdown(void);
static void present_resolve(void);
static void interp_target_destroy(void);
#include "d3d8_overlay.h"
#include "d3d8_touch.h"
#include "d3d8_movie.h"

/* ================================================================
 * Public frame pump (called from recompiled game code)
 * ================================================================ */
void d3d8_PresentFrame(void)
{
    /* Pump Windows messages */
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) ExitProcess(0);
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    /* Present the backbuffer (VSync = 1) */
    if (rhi_device_ready()) {
        present_resolve();
        rhi_present(1);
    }
}

/* ================================================================
 * Internal accessors (used by d3d8_resources/shaders/states)
 * ================================================================ */

IDirect3DDevice8    *d3d8_GetDevice(void) { return &g_device; }
UINT d3d8_GetBackBufferWidth(void)  { return g_device_state.width; }
UINT d3d8_GetBackBufferHeight(void) { return g_device_state.height; }
HWND                 d3d8_GetHWND(void) { return g_device_state.hwnd; }
UINT                 d3d8_GetBackbufferWidth(void) { return g_device_state.width; }
UINT                 d3d8_GetBackbufferHeight(void) { return g_device_state.height; }

/* The size the guest believes it presents at, which is what its
 * pre-transformed (XYZRHW) vertices are measured in. The same as the back
 * buffer until a host renders larger than the guest asked; then every
 * screen-space quad must still be divided by the guest's 640x480, or a
 * scaled-up window draws its menus in the top-left quarter. Set by the HLE
 * from the title's own present parameters; unset means the back buffer. */
static UINT g_guest_width, g_guest_height;
void xbox_D3D8SetGuestSize(UINT width, UINT height)
{
    g_guest_width = width;
    g_guest_height = height;
}
/* Falls back to the presentation size rather than the scene size: those
 * were the same thing before the host could render larger, and a caller
 * that never set a guest size wants the smaller of the two -- dividing a
 * screen-space quad by the scene size would shrink it. */
UINT d3d8_GetGuestWidth(void)  { return g_guest_width  ? g_guest_width  : g_device_state.present_width; }

/* The bound target's size in the guest's pixels: an offscreen target's own
 * (created at the size the title asked for), else the guest's back buffer.
 * What pre-transformed vertices are measured against. */
void d3d8_GetTargetGuestSize(UINT *w, UINT *h)
{
    if (g_cur_rt && g_cur_rt->width && g_cur_rt->height) {
        *w = g_cur_rt->width;
        *h = g_cur_rt->height;
    } else {
        *w = d3d8_GetGuestWidth();
        *h = d3d8_GetGuestHeight();
    }
}

RhiImage *d3d8_GetSceneImage(void)      { return g_device_state.rhi_scene_image; }
RhiView  *d3d8_GetSceneView(void)       { return g_device_state.rhi_scene_srv; }
RhiView  *d3d8_GetDefaultTargetView(void) { return g_device_state.rhi_default_rtv; }

/* The device's depth as a shader input (d3d8_depthcopy.c), NULL where the
 * backend could not make it sampleable. Remade if the image is. */
RhiView *d3d8_GetDepthSampledView(void)
{
    static RhiView  *view;
    static RhiImage *of;
    RhiViewDesc vd;

    if (!g_device_state.depth_image)
        return NULL;
    if (view && of == g_device_state.depth_image)
        return view;
    if (view)
        rhi_view_destroy(view);
    of = g_device_state.depth_image;
    memset(&vd, 0, sizeof vd);
    vd.format = RHI_FORMAT_D24_UNORM_S8_UINT;
    vd.dim = RHI_VIEW_DIM_2D;
    vd.mip_count = 1;
    vd.layer_count = 1;
    view = rhi_view_create(of, RHI_VIEW_SAMPLED, &vd);
    return view;
}

RhiImage *d3d8_GetDepthImage(void) { return g_device_state.depth_image; }

/* What the device's depth holds, for d3d8_depthcopy.c. The host always keeps
 * Z, but a draw made with D3DZB_USEW writes W on the Xbox -- eye distance as
 * a fraction of the projection's far W, linear where Z is hyperbolic -- and a
 * title that reads its depth as colour reads that. Rainbow Six 3 draws its
 * world W-buffered and weights a distance haze by the result: read as Z,
 * everything a few metres off was at the far plane and the haze covered the
 * picture. The projection of the last W-buffered draw that wrote the device's
 * depth is kept, so the copy can turn Z back into W, until a full clear of
 * that depth forgets it. */
static struct { int valid; float m33, m34, m43, m44; } g_wbuffer;

static D3D8Surface *g_auto_ds;
static D3D8Surface *g_cur_ds;

void d3d8_NoteDepthWrite(const DWORD *rs)
{
    const D3DMATRIX *p;

    if (!rs || rs[D3DRS_ZENABLE] != 2u /* D3DZB_USEW */ || !rs[D3DRS_ZWRITEENABLE] ||
        !g_cur_ds || g_cur_ds != g_auto_ds)
        return;
    /* A program's W-buffered draw writes W itself (d3d8_vsh_wbuffer_on), so
     * there is no Z to turn back into W: the copy takes the depth as it is. */
    if (d3d8_shaders_draw_is_program() && d3d8_vsh_wbuffer_on()) {
        g_wbuffer.valid = 0;
        return;
    }
    p = &g_device_state.transforms[D3DTS_PROJECTION];
    g_wbuffer.valid = 1;
    g_wbuffer.m33 = p->_33;
    g_wbuffer.m34 = p->_34;
    g_wbuffer.m43 = p->_43;
    g_wbuffer.m44 = p->_44;
}

int d3d8_GetWBufferProjection(float out[4])
{
    if (!g_wbuffer.valid)
        return 0;
    out[0] = g_wbuffer.m33;
    out[1] = g_wbuffer.m34;
    out[2] = g_wbuffer.m43;
    out[3] = g_wbuffer.m44;
    return 1;
}

/* Guest render-target pixels to host pixels, for the viewport and the
 * scissor rectangle -- the two pieces of state a title hands us measured
 * in pixels rather than normalised.
 *
 * Only the scene target is scaled today. A title's own offscreen target is
 * still created at the size it asked for, so anything bound there keeps a
 * factor of one; that is what lets render-target scaling be a later step
 * rather than a precondition. */
static float rt_scale_x(void)
{
    if (g_cur_rt)       /* made at the scene's scale, or the title's size */
        return g_cur_rt->host_scale > 1 ? (float)g_cur_rt->host_scale : 1.0f;
    if (!g_device_state.present_width)
        return 1.0f;
    return (float)g_device_state.width / (float)g_device_state.present_width;
}

static float rt_scale_y(void)
{
    if (g_cur_rt)
        return g_cur_rt->host_scale > 1 ? (float)g_cur_rt->host_scale : 1.0f;
    if (!g_device_state.present_height)
        return 1.0f;
    return (float)g_device_state.height / (float)g_device_state.present_height;
}

/* xbox_D3D8KeepPresented: the frame as it reaches the swap chain. */
static BOOL     g_keep_presented;
static uint8_t *g_presented;
static UINT     g_presented_w, g_presented_h;

void xbox_D3D8KeepPresented(BOOL on) { g_keep_presented = on; }

const uint8_t *xbox_D3D8Presented(UINT *width, UINT *height)
{
    if (width) *width = g_presented_w;
    if (height) *height = g_presented_h;
    return g_presented;
}

/* The frame number dumps are keyed to (xbox_D3D8SetTickSource): the
 * lockstep tick, so a recording replayed at two resolutions, or on two
 * renderers, dumps the very same frames to compare. */
static uint32_t (*g_tick_source)(void);

void xbox_D3D8SetTickSource(uint32_t (*tick)(void))
{
    g_tick_source = tick;
}

/* RECOMP_PRESENT_DUMP=<prefix>: what reached the window, as BMP, every
 * RECOMP_PRESENT_DUMP_EVERY_MS (default 5000), at most _MAX (default 24).
 * The frame dumps (RECOMP_HLE_D3D8_DUMP) show the title's own frame; this
 * shows the bars, a part of the frame shown alone (xbox_D3D8SetPresentCrop)
 * and the overlay, as the player sees them.
 *
 * RECOMP_PRESENT_DUMP_TICKS=<t>,<t>,...: instead, the first frame presented
 * at each of those ticks (xbox_D3D8SetTickSource), named <prefix>t<tick>.bmp
 * -- the same frames whatever the resolution or the renderer, for a replayed
 * recording. An entry <a>-<b> is every tick from a to b, <a>-<b>/<n> every
 * n-th.
 *
 * Each dump is written here, inside the present, on the drawing thread: with
 * the guest lock on (an ARM host) a write to a slow disk holds it, and the
 * vblank and every interrupt with it, for as long as the write takes. Timings
 * taken with a dump on (frame pacing, the guest lock, the network) can show
 * stalls the game does not have. */
#define DUMP_TICKS_MAX 8192
static BOOL g_interp_on;        /* an in-between frame is being drawn (below) */

static void dump_presented(void)
{
    static int ready = -1, count, max = 24, nticks, next_tick, frames = 1, run_left, run_index;
    static int scene = -1;
    static uint32_t ticks[DUMP_TICKS_MAX], run_tick;
    static char prefix[512];
    static unsigned long long every = 5000, next;
    unsigned long long now;
    uint32_t w = 0, h = 0, y, tick = 0;
    int index = 0;
    uint8_t *px;
    char path[600];
    FILE *f;

    if (ready < 0) {
        const char *p = getenv("RECOMP_PRESENT_DUMP");
        const char *e = getenv("RECOMP_PRESENT_DUMP_EVERY_MS");
        const char *m = getenv("RECOMP_PRESENT_DUMP_MAX");
        const char *t = getenv("RECOMP_PRESENT_DUMP_TICKS");
        const char *n = getenv("RECOMP_PRESENT_DUMP_FRAMES");
        ready = p && *p;
        if (ready)
            snprintf(prefix, sizeof prefix, "%s", p);
        if (e && *e) every = strtoull(e, NULL, 10);
        if (m && *m) max = atoi(m);
        /* RECOMP_PRESENT_DUMP_FRAMES=<n>: that many presents in a row from
         * each tick -- with frame interpolation, the in-between frames too. */
        if (n && atoi(n) > 1) frames = atoi(n);
        while (t && *t && nticks < DUMP_TICKS_MAX) {
            uint32_t a = (uint32_t)strtoul(t, (char **)&t, 10), b = a, step = 1;

            if (*t == '-') {
                b = (uint32_t)strtoul(t + 1, (char **)&t, 10);
                if (*t == '/')
                    step = (uint32_t)strtoul(t + 1, (char **)&t, 10);
                if (!step)
                    step = 1;
            }
            for (; a <= b && nticks < DUMP_TICKS_MAX; a += step)
                ticks[nticks++] = a;
            while (*t == ',' || *t == ' ')
                t++;
        }
    }
    if (!ready || count >= max)
        return;
    if (nticks && run_left > 0) {
        run_left--;                     /* the presents after a tick's first */
        tick = run_tick;
        index = ++run_index;
    } else if (nticks) {
        if (!g_tick_source || next_tick >= nticks)
            return;
        tick = g_tick_source();
        if (tick < ticks[next_tick])
            return;
        while (next_tick < nticks && ticks[next_tick] <= tick)
            next_tick++;
        run_tick = tick;
        run_left = frames - 1;
        run_index = 0;
    } else {
        /* RECOMP_PRESENT_DUMP_AFTER_MS=<ms>: by the clock, from that long
         * after the first present (free-running, where there is no tick). */
        static unsigned long long start, after = ~0ull;
        now = GetTickCount64();
        if (after == ~0ull) {
            const char *a = getenv("RECOMP_PRESENT_DUMP_AFTER_MS");
            after = a && *a ? strtoull(a, NULL, 10) : 0;
            start = now;
        }
        if (now < start + after)
            return;
        if (next && now < next)
            return;
        next = now + every;
    }
    /* RECOMP_PRESENT_DUMP_SCENE=1: the scene target itself, at the size it
     * was rendered (RECOMP_RES_SCALE times the title's), not the window's
     * picture of it -- one-pixel cracks average away on the way down. Both
     * are RGBA8. */
    if (scene < 0)
    {
        const char *v = getenv("RECOMP_PRESENT_DUMP_SCENE");
        scene = v && *v && strcmp(v, "0") != 0;
    }
    if (scene && d3d8_GetSceneImage()) {
        RhiImageDesc sd;

        rhi_image_get_desc(d3d8_GetSceneImage(), &sd);
        w = sd.width;
        h = sd.height;
    } else if (rhi_swapchain_readback(NULL, 0, &w, &h) != 0) {
        return;
    }
    if (!w || !h || !(px = (uint8_t *)malloc((size_t)w * h * 4u)))
        return;
    if (scene && d3d8_GetSceneImage()
            ? rhi_image_readback(d3d8_GetSceneImage(), 0, px, w * 4u) == 0
            : rhi_swapchain_readback(px, w * 4u, &w, &h) == 0) {
        /* An in-between frame (frame interpolation) is named with an i. */
        if (tick && frames > 1)
            snprintf(path, sizeof path, "%st%05u-%d%s.bmp", prefix, tick, index,
                     g_interp_on ? "i" : "");
        else if (tick)
            snprintf(path, sizeof path, "%st%05u%s.bmp", prefix, tick, g_interp_on ? "i" : "");
        else
            snprintf(path, sizeof path, "%s%03d.bmp", prefix, count);
        count++;
        if ((f = fopen(path, "wb")) != NULL) {
            uint8_t hdr[54];
            memset(hdr, 0, sizeof hdr);
            hdr[0] = 'B'; hdr[1] = 'M';
            *(uint32_t *)(hdr + 2) = 54u + w * h * 4u;
            *(uint32_t *)(hdr + 10) = 54;
            *(uint32_t *)(hdr + 14) = 40;
            *(int32_t *)(hdr + 18) = (int32_t)w;
            *(int32_t *)(hdr + 22) = (int32_t)h;
            *(uint16_t *)(hdr + 26) = 1;
            *(uint16_t *)(hdr + 28) = 32;
            fwrite(hdr, 1, sizeof hdr, f);
            /* The readback is RGBA (rhi_swapchain_readback) and a BMP's
             * pixels are BGRA: written as read, every dump had red and blue
             * swapped -- Mexican Mission's adobe came out blue. */
            for (y = 0; y < w * h; y++) {
                uint8_t t = px[y * 4u];

                px[y * 4u] = px[y * 4u + 2];
                px[y * 4u + 2] = t;
            }
            for (y = h; y-- > 0; )              /* bottom-up */
                fwrite(px + (size_t)y * w * 4u, 4, w, f);
            fclose(f);
        }
    }
    free(px);
}

static void keep_presented(void)
{
    uint32_t w = 0, h = 0;
    uint8_t *buf;

    dump_presented();
    if (!g_keep_presented || rhi_swapchain_readback(NULL, 0, &w, &h) != 0 || !w || !h)
        return;
    buf = (uint8_t *)realloc(g_presented, (size_t)w * h * 4u);
    if (!buf)
        return;
    g_presented = buf;
    if (rhi_swapchain_readback(g_presented, w * 4u, &w, &h) == 0) {
        g_presented_w = w;
        g_presented_h = h;
    }
}

static void present_scene(void);

/* Every way a frame reaches the screen comes through here: put the scene
 * on it, at the shape d3d8_display_wide_now gives for this frame, then
 * note the frame done. */
static void follow_vrr(void);

static void two_d_tag_frame(void);

static void present_resolve(void)
{
    follow_vrr();
    two_d_tag_frame();
    present_scene();
    d3d8_display_frame_done();
}

/* xbox_D3D8SetFullscreen: set by the window's thread, acted on here, on the
 * thread that presents, because the swap chain is not the window thread's
 * to change. */
static volatile LONG g_fullscreen;

void xbox_D3D8SetFullscreen(BOOL on)
{
    InterlockedExchange(&g_fullscreen, on ? 1 : 0);
}

/* Variable refresh only while the window owns its screen: windowed, the
 * compositor shows frames at the display's fixed rate whatever the swap
 * chain does, and presenting without waiting would only tear. */
static void follow_vrr(void)
{
    static int setting = -1, applied = -1;
    int want;

    if (setting < 0)
        setting = recomp_config_bool("RECOMP_VRR", "vrr", 1);
    want = setting && InterlockedCompareExchange(&g_fullscreen, 0, 0);
    if (want != applied) {
        applied = want;
        rhi_swapchain_set_vrr(want);
    }
}

/* Set while drawing something positioned in screen coordinates the title
 * worked out itself, rather than through its projection. See
 * d3d8_SetTwoDSqueeze. */
static BOOL g_2d_squeeze;
/* Whether the draw in hand is screen-space at all, widescreen or not: the
 * shader path's verdict before the widescreen gate. For the tag report. */
static BOOL g_2d_screen_space;
/* Where the title says its next screen-space draws belong
 * (xbox_D3D8SetTwoDPlacement), and which of its call sites they come from. */
static int      g_2d_placement = XBOX_D3D8_2D_AUTO;
static uint32_t g_2d_tag;
/* The edge a squeezed draw is anchored to: LEFT, RIGHT or CENTRE. The
 * title's placement for LEFT and RIGHT; chosen per draw for SIDE. */
static int      g_2d_anchor = XBOX_D3D8_2D_CENTRE;

/* The widescreen 2D squeeze (see apply_host_viewport) as a horizontal
 * factor about an anchor, both in host pixels of the scene. FALSE when no
 * squeeze applies to the draw in hand. The anchor is the middle of the
 * picture, or its left or right edge for a draw the title has pinned
 * there: a health bar in a 4:3 corner stays in the 16:9 corner.
 *
 * Everything that positions a 2D draw in pixels has to go through this
 * together. The viewport alone is not enough: a title that clips a menu
 * with a scissor rectangle hands it in the same 4:3 pixels, and a squeezed
 * draw under an unsqueezed scissor comes out cut off at the old edge --
 * TimeSplitters 2's character portraits and difficulty list both were. */
static BOOL two_d_squeeze(float *k_out, float *cx_out);

/* Hor+ by field of view (xbox_D3D8SetVerticalZoom): how much taller than
 * the title asked a 3D viewport on the screen is drawn, about the middle of
 * the picture. 1 is off. */
static float g_3d_vzoom = 1.0f;

/* The vertical zoom for the draw in hand, about cy_out in host pixels of
 * the scene, or FALSE: off, a screen-space draw, an offscreen target, or a
 * frame shown at 4:3. */
static BOOL three_d_vzoom(float *zoom_out, float *cy_out)
{
    if (g_3d_vzoom == 1.0f || g_2d_screen_space || g_cur_rt ||
        !g_device_state.height || !d3d8_display_wide_now())
        return FALSE;
    *zoom_out = g_3d_vzoom;
    *cy_out = (float)g_device_state.height * 0.5f;
    return TRUE;
}

static void apply_host_viewport(void);

void xbox_D3D8SetVerticalZoom(float zoom)
{
    if (!(zoom >= 1.0f && zoom <= 4.0f))
        zoom = 1.0f;
    if (zoom == g_3d_vzoom)
        return;
    if (g_3d_vzoom == 1.0f)
        fprintf(stderr, "D3D8 display: the title widens its own field of view; 3D "
                "viewports are drawn %.4gx taller about the middle, which crops the "
                "rows that added\n", (double)zoom);
    g_3d_vzoom = zoom;
    apply_host_viewport();
}

static BOOL two_d_squeeze(float *k_out, float *cx_out)
{
    float k, span;

    if (!g_2d_squeeze || !g_device_state.height)
        return FALSE;
    /* Offscreen, only in the title's own picture of the frame: what is
     * drawn there reaches the screen stretched like everything else. Pro
     * Evolution Soccer 5 draws its match HUD into its scene texture. */
    if (g_cur_rt && !scene_sized(g_cur_rt->width, g_cur_rt->height))
        return FALSE;
    k = ((float)g_device_state.width * 9.0f) /
        ((float)g_device_state.height * 16.0f);
    if (!(k > 0.0f && k < 1.0f))
        return FALSE;
    *k_out = k;
    span = g_cur_rt ? (float)g_cur_rt->width * rt_scale_x()
                    : (float)g_device_state.width;
    if (g_2d_anchor == XBOX_D3D8_2D_LEFT)
        *cx_out = 0.0f;
    else if (g_2d_anchor == XBOX_D3D8_2D_RIGHT)
        *cx_out = span;
    else
        *cx_out = span * 0.5f;
    return TRUE;
}

/* Put the scene on the back buffer, immediately before presenting it.
 * Nothing to do while unscaled: the scene target is the back buffer, and
 * this is the one call that has to stay free in that case. */
/* xbox_D3D8SetWindowSize: the drawable's size in pixels, from the window's
 * owner, where there is no HWND to ask (a CAMetalLayer on Apple). */
static volatile LONG g_window_w, g_window_h;

void xbox_D3D8SetWindowSize(UINT width, UINT height)
{
    InterlockedExchange(&g_window_w, (LONG)width);
    InterlockedExchange(&g_window_h, (LONG)height);
}

/* The size the swap chain should be: the window's client area. FALSE when
 * nothing says (no window, or an owner that has not reported one yet). */
static BOOL window_size(const D3D8DeviceState *s, UINT *w, UINT *h)
{
#if defined(_WIN32)
    RECT rc;

    if (!s->hwnd || !GetClientRect(s->hwnd, &rc))
        return FALSE;
    *w = (UINT)(rc.right - rc.left);
    *h = (UINT)(rc.bottom - rc.top);
    return TRUE;
#else
    (void)s;
    *w = (UINT)InterlockedCompareExchange(&g_window_w, 0, 0);
    *h = (UINT)InterlockedCompareExchange(&g_window_h, 0, 0);
    return *w && *h;
#endif
}

/* What draws over every presented frame after the picture, the overlay and
 * the touch controls: the in-game menu (src/hle/hle_menu.cpp). Called on the
 * presenting thread, with the swap chain's view and size. */
static void (*g_ui_hook)(void *out_view, unsigned width, unsigned height);

void xbox_D3D8SetUiHook(void (*draw)(void *out_view, unsigned width, unsigned height))
{
    g_ui_hook = draw;
}

static void present_scene(void)
{
    D3D8DeviceState *s = &g_device_state;
    D3D8DisplayFit fit;
    UINT w, h;

    if (!rhi_swapchain_view() || !s->rhi_scene_srv)
        return;

    /* Follow the window. DXGI stretches the back buffer to the client
     * rectangle whatever shape it is, which is the one way a scene that is
     * right all the way through still reaches the screen distorted. Keep
     * the buffer the size of the window and the stretch is the identity;
     * the fit below then puts bars around the picture instead. */
    if (window_size(s, &w, &h)) {
        if (w && h && (w != s->swap_width || h != s->swap_height)) {
            if (rhi_swapchain_resize(w, h) == 0) {
                s->swap_width = w;
                s->swap_height = h;
            }
            if (!rhi_swapchain_view())
                return;                 /* try again on the next frame */
        }
    }

    {
        UINT shape_w, shape_h;

        float crop[4];

        d3d8_display_output_shape(s->width, s->height, &shape_w, &shape_h);
        /* Only part shown (xbox_D3D8SetPresentCrop): that part's shape. */
        if (d3d8_display_crop(crop)) {
            shape_w = (UINT)((float)shape_w * crop[2] * 1000.0f + 0.5f);
            shape_h = (UINT)((float)shape_h * crop[3] * 1000.0f + 0.5f);
        }
        fit = d3d8_display_fit(shape_w, shape_h, s->swap_width, s->swap_height);
    }
    d3d8_display_resolve(s->rhi_scene_srv, s->width, s->height, rhi_swapchain_view(), fit);
    d3d8_overlay_present(rhi_swapchain_view(), s->swap_width, s->swap_height, fit.x, fit.y, fit.h);
    d3d8_touch_draw(rhi_swapchain_view(), s->swap_width, s->swap_height);
    if (g_ui_hook)
        g_ui_hook(rhi_swapchain_view(), s->swap_width, s->swap_height);
    keep_presented();
}

/* The scissor rectangle, from the Xbox's D3DDevice_SetScissors. The host
 * keeps one: D3D11 applies one scissor per viewport, and what titles clip
 * with it -- a scrolling text box, a minimap -- is one rectangle. More than
 * one, or an exclusive scissor (draw outside the rectangles), cannot be
 * expressed here and is applied as no scissor, said once. Coordinates are
 * render-target pixels, as on the Xbox; when the host renders larger than
 * the guest they will need scaling, like the viewport. */
static BOOL       g_scissor_enabled;
static RhiRect    g_scissor;
static UINT       g_scissor_count;
static BOOL       g_scissor_exclusive;
static D3DRECT    g_scissor_rect;

void xbox_D3D8SetScissors(UINT count, BOOL exclusive, const D3DRECT *rects)
{
    static int said;

    if (!rects)
        count = 0;
    g_scissor_count = count;
    g_scissor_exclusive = exclusive;
    memset(&g_scissor_rect, 0, sizeof g_scissor_rect);
    if (count)
        g_scissor_rect = rects[0];
    g_scissor_enabled = count >= 1 && !exclusive;
    if (g_scissor_enabled) {
        g_scissor.left   = rects[0].x1;
        g_scissor.top    = rects[0].y1;
        g_scissor.right  = rects[0].x2;
        g_scissor.bottom = rects[0].y2;
    }
    if ((count > 1 || (count && exclusive)) && !said++)
        fprintf(stderr, "D3D8: SetScissors with %u rectangle(s)%s: the host applies at most "
                        "one inclusive rectangle\n", count, exclusive ? ", exclusive" : "");
    /* RECOMP_SCISSOR_LOG=<tick>: every scissor set during that tick. */
    {
        static long at = -2;
        if (at == -2) {
            const char *v = getenv("RECOMP_SCISSOR_LOG");
            at = v && *v ? atol(v) : -1;
        }
        if (at >= 0 && g_tick_source && (long)g_tick_source() == at)
            fprintf(stderr, "[SCISSOR] tick %ld: %u rect(s)%s %ld,%ld-%ld,%ld\n", at, count,
                    exclusive ? " exclusive" : "", count ? (long)rects[0].x1 : 0L,
                    count ? (long)rects[0].y1 : 0L, count ? (long)rects[0].x2 : 0L,
                    count ? (long)rects[0].y2 : 0L);
    }
}

BOOL xbox_D3D8GetScissors(UINT *count, BOOL *exclusive, D3DRECT *rect)
{
    if (count)     *count = g_scissor_count;
    if (exclusive) *exclusive = g_scissor_exclusive;
    if (rect)      *rect = g_scissor_rect;
    return g_scissor_count != 0;
}

/*
 * The scissor in a frame interpolation's in-between frame (d3d8_SetScissorWarp,
 * hle_d3d8_interp.c). A title that draws what it sees through a doorway
 * clipped to the doorway's rectangle on screen -- TimeSplitters 2 sets about
 * fifty a frame, one per arch and door the view passes through -- clips the
 * in-between frame's rooms to where the doorways were in the newer frame,
 * while the walls around them have turned part of the way back; on a fast
 * turn whole rooms behind the arches came out as sky. So while one is drawn,
 * each rectangle inside the viewport is carried along with the camera's turn
 * since the newer frame: its corners as directions from the eye, turned, and
 * projected again; a side on the viewport's edge stays there (the doorway
 * goes on past it). r: that turn (3x3, camera space, column vectors, the
 * camera looking down -z); sx, sy: the projection's x and y scales.
 */
static int    g_scissor_warp;
static double g_warp_r[9], g_warp_sx, g_warp_sy;

void d3d8_SetScissorWarp(const double *r, double sx, double sy)
{
    g_scissor_warp = r && sx > 0.0 && sy > 0.0;
    if (g_scissor_warp) {
        memcpy(g_warp_r, r, sizeof g_warp_r);
        g_warp_sx = sx;
        g_warp_sy = sy;
    }
}

static void warp_scissor(float *l, float *t, float *r, float *b)
{
    const D3DVIEWPORT8 *vp = &g_device_state.viewport;
    double X = vp->X, Y = vp->Y, W = vp->Width, H = vp->Height;
    double cx = X + W * 0.5, cy = Y + H * 0.5, nl = 1e30, nt = 1e30, nr = -1e30, nb = -1e30;
    int at_l, at_t, at_r, at_b, i;

    if (W < 2.0 || H < 2.0)
        return;
    at_l = *l <= X + 0.5;
    at_t = *t <= Y + 0.5;
    at_r = *r >= X + W - 1.5;
    at_b = *b >= Y + H - 1.5;
    if (at_l && at_t && at_r && at_b)
        return;                                  /* the whole view */
    /* A band the view's whole width is a letterbox or a split screen's half
     * (as scissor_ignored below keeps it), not a doorway: kept as it is.
     * Future Perfect splits the screen with scissors over one viewport of
     * the whole screen, and player 1's half, carried with the turn and
     * widened for rounding, let its sky over player 2's top rows: an orange
     * line across the middle of every in-between frame. */
    if (at_l && at_r)
        return;
    for (i = 0; i < 4; i++) {
        double u = (i & 1) ? *r : *l, v = (i & 2) ? *b : *t;
        double dx = (u - cx) / (W * 0.5) / g_warp_sx, dy = (cy - v) / (H * 0.5) / g_warp_sy;
        double ex = g_warp_r[0] * dx + g_warp_r[1] * dy - g_warp_r[2];
        double ey = g_warp_r[3] * dx + g_warp_r[4] * dy - g_warp_r[5];
        double ez = g_warp_r[6] * dx + g_warp_r[7] * dy - g_warp_r[8];
        double pu, pv;

        if (ez > -1e-3) {                        /* turned past the side: all of it */
            *l = (float)X; *t = (float)Y; *r = (float)(X + W); *b = (float)(Y + H);
            return;
        }
        pu = cx + g_warp_sx * ex / -ez * W * 0.5;
        pv = cy - g_warp_sy * ey / -ez * H * 0.5;
        nl = pu < nl ? pu : nl; nr = pu > nr ? pu : nr;
        nt = pv < nt ? pv : nt; nb = pv > nb ? pv : nb;
    }
    if (at_l) nl = X;
    if (at_t) nt = Y;
    if (at_r) nr = X + W;
    if (at_b) nb = Y + H;
    nl -= 2.0; nt -= 2.0; nr += 2.0; nb += 2.0;  /* the rounding of both frames */
    *l = (float)(nl < X ? X : nl);
    *t = (float)(nt < Y ? Y : nt);
    *r = (float)(nr > X + W ? X + W : nr);
    *b = (float)(nb > Y + H ? Y + H : nb);
}

/*
 * Drawn without the title's scissors (xbox_D3D8SetScissorsOff).
 * TimeSplitters 2 clips each room it sees through a doorway to the
 * doorway's rectangle on screen (about fifty a frame), and the sky it shows
 * through one -- drawn flat, with no depth test -- too. In play that only
 * spares drawing: its frames come out the same without them, pixel for
 * pixel, HUD and all, but for the hairlines below (24 Nov 2026, compared
 * over whole recordings). Two things go wrong with them here:
 *  - the rectangles are whole console pixels, so at a higher resolution a
 *    hairline of sky shows along pillar and door edges, and flickers as
 *    the view moves, where a wall's edge falls inside a pixel the
 *    rectangle leaves out;
 *  - in frame interpolation's in-between frames they are where the newer
 *    frame had them, so while the player turned and walked whole slabs of
 *    rooms near the screen's edge were cut off and the sky showed, or the
 *    sky was painted over the wall beside a doorway. Carrying them along
 *    with the turn (d3d8_SetScissorWarp) cannot follow a walk: near
 *    doorways move more than far ones.
 * A title that says so is drawn without them, in the in-between frames only
 * or in its own frames too -- but for a band the viewport's whole width and
 * not its height, a letterbox or a split screen's half (TS2's end of a match
 * letterboxes with one; dropped, its 3D streaks went over the bars). Set
 * only while it holds: TS2's split screen keeps each half to its rectangle
 * with a scissor (dropped, a player's sky was drawn over the other half),
 * and its menus' list boxes and character select need theirs.
 */
static int g_scissors_off;                 /* XBOX_D3D8_SCISSORS_* */
static int g_interp_redraw;

void xbox_D3D8SetScissorsOff(int mode)
{
    static int said;
    if (mode != g_scissors_off && said < 8) {
        said++;
        fprintf(stderr, "D3D8: %s\n",
                mode == XBOX_D3D8_SCISSORS_OFF ? "drawn without the title's scissors"
                : mode == XBOX_D3D8_SCISSORS_OFF_INBETWEEN
                ? "in-between frames drawn without the title's scissors"
                : mode == XBOX_D3D8_SCISSORS_OFF_WORLD
                ? "the world drawn without the title's scissors (its 2D keeps them)"
                : "the title's scissors kept");
    }
    g_scissors_off = mode;
}

void d3d8_SetInterpRedraw(int on)
{
    g_interp_redraw = on;
}

static int scissor_ignored(void)
{
    static int test = -1;
    int mode = g_scissors_off;

    /* RECOMP_SCISSOR_TEST (diagnostic): "off" ignores every scissor all the
     * time, "keep" keeps them all; otherwise as the title asked. */
    if (test < 0) {
        const char *v = getenv("RECOMP_SCISSOR_TEST");
        test = !v ? 0 : !strcmp(v, "off") ? 1 : !strcmp(v, "keep") ? 2 : 0;
    }
    if (test)
        return test == 1;
    if (!(mode == XBOX_D3D8_SCISSORS_OFF || mode == XBOX_D3D8_SCISSORS_OFF_WORLD ||
          (mode == XBOX_D3D8_SCISSORS_OFF_INBETWEEN && g_interp_redraw)))
        return 0;
    /* The world only: a draw that tests depth. Future Perfect's HUD wipes a
     * panel in through a rectangle with the depth test off; its rooms seen
     * through a gap test depth (26 Nov 2026: every scissored draw of a
     * frame of 2401 logged). */
    if (mode == XBOX_D3D8_SCISSORS_OFF_WORLD) {
        const DWORD *rs = d3d8_GetRenderStates();
        if (!rs || !rs[D3DRS_ZENABLE])
            return 0;
    }
    /* A band the viewport's whole width but not its height is a letterbox
     * or a split screen's half, which the title keeps its view to (TS2's
     * end of a match: its 3D streaks went over the bars): kept. */
    {
        const D3DVIEWPORT8 *vp = &g_device_state.viewport;
        double X = vp->X, Y = vp->Y, W = vp->Width, H = vp->Height;
        if (W >= 2.0 && H >= 2.0 && g_scissor.left <= X + 0.5 && g_scissor.right >= X + W - 1.5 &&
            (g_scissor.top > Y + 0.5 || g_scissor.bottom < Y + H - 1.5))
            return 0;
    }
    return 1;
}

BOOL d3d8_GetScissor(RhiRect *out)
{
    if (g_scissor_enabled) {
        int ignored = scissor_ignored();
        /* RECOMP_SCISSOR_STATS=1: of the draws with a scissor, how many
         * ignored it, each 200,000. */
        static int stats = -1;
        static unsigned long kept, dropped;
        if (stats < 0)
            stats = getenv("RECOMP_SCISSOR_STATS") != NULL;
        if (stats) {
            if (ignored) dropped++; else kept++;
            if ((kept + dropped) % 200000u == 0)
                fprintf(stderr, "[SCISSOR] %lu ignored, %lu kept, mode %d\n",
                        dropped, kept, g_scissors_off);
        }
        if (ignored)
            return FALSE;
    }
    if (out) {
        float sx = rt_scale_x(), sy = rt_scale_y();
        float gl = (float)g_scissor.left, gt = (float)g_scissor.top;
        float gr = (float)g_scissor.right, gb = (float)g_scissor.bottom;
        float left, right, k, cx, top, bottom;

        if (g_scissor_warp && g_scissor_enabled)
            warp_scissor(&gl, &gt, &gr, &gb);
        left = gl * sx;
        right = gr * sx;
        /* Stored as the title gave them, converted here, so the stored
         * rectangle stays comparable with anything else in guest pixels
         * and GetScissors keeps answering in the title's own units. */
        top = gt * sy;
        bottom = gb * sy;
        float zoom, cy;

        if (two_d_squeeze(&k, &cx)) {
            left  = cx + (left  - cx) * k;
            right = cx + (right - cx) * k;
        }
        /* And a 3D draw's with its viewport (apply_host_viewport). */
        if (three_d_vzoom(&zoom, &cy)) {
            top    = cy + (top    - cy) * zoom;
            bottom = cy + (bottom - cy) * zoom;
        }
        out->left   = (int32_t)left;
        out->top    = (int32_t)top;
        out->right  = (int32_t)right;
        out->bottom = (int32_t)bottom;
    }
    return g_scissor_enabled;
}
UINT d3d8_GetGuestHeight(void) { return g_guest_height ? g_guest_height : g_device_state.present_height; }
const DWORD         *d3d8_GetRenderStates(void) { return g_device_state.render_states; }
const DWORD         *d3d8_GetTSS(DWORD stage) { return (stage < MAX_TEXTURE_STAGES) ? g_device_state.tss[stage] : NULL; }
IDirect3DBaseTexture8 *d3d8_GetStageTexture(DWORD stage) { return (stage < 4) ? g_cur_textures[stage] : NULL; }
const D3DMATRIX     *d3d8_GetTransform(D3DTRANSFORMSTATETYPE type) {
    return ((DWORD)type < MAX_TRANSFORMS) ? &g_device_state.transforms[(DWORD)type] : NULL;
}

const D3DLIGHT8     *d3d8_GetLight(DWORD index) {
    return (index < MAX_LIGHTS) ? &g_device_state.lights[index] : NULL;
}

BOOL                 d3d8_GetLightEnable(DWORD index) {
    return (index < MAX_LIGHTS) ? g_device_state.light_enable[index] : FALSE;
}

const D3DMATERIAL8  *d3d8_GetMaterial(void) {
    return &g_device_state.material;
}

DWORD                d3d8_GetCurrentFVF(void) {
    return g_cur_vb ? ((D3D8VertexBuffer *)g_cur_vb)->fvf : 0;
}

UINT                 d3d8_GetNumLights(void) {
    return MAX_LIGHTS;
}

/* ================================================================
 * Device creation (the backend makes the device and swap chain)
 * ================================================================ */

static HRESULT create_device_and_swap_chain(
    D3D8DeviceState *state,
    D3DPRESENT_PARAMETERS *pp)
{
    RhiDeviceDesc dd;

    rhi_select_backend(NULL);
    memset(&dd, 0, sizeof(dd));
    dd.window = pp->hDeviceWindow;
    dd.width = pp->BackBufferWidth ? pp->BackBufferWidth : 640;
    dd.height = pp->BackBufferHeight ? pp->BackBufferHeight : 480;
    dd.buffer_count = pp->BackBufferCount ? pp->BackBufferCount : 1;
    dd.windowed = pp->Windowed ? 1 : 0;
#ifdef _DEBUG
    dd.debug = 1;
#endif
    if (rhi_device_create(&dd) != 0)
        return E_FAIL;

    state->hwnd = pp->hDeviceWindow;

    /* The swap chain matches the window and the guest's presentation size;
     * the scene is whatever the display policy makes of it. */
    state->present_width = dd.width;
    state->present_height = dd.height;
    state->swap_width = dd.width;
    state->swap_height = dd.height;
    d3d8_display_scene_size(state->present_width, state->present_height,
                            &state->width, &state->height);
    /* Offscreen targets are made at the scene's own scale (d3d8_offscreen_
     * scale): the same whole factor on both axes, or none. */
    {
        UINT pw = state->present_width, ph = state->present_height, s = 1;

        if (pw && ph && state->width % pw == 0 && state->height % ph == 0 &&
            state->width / pw == state->height / ph)
            s = state->width / pw;
        else if (state->width != pw || state->height != ph)
            fprintf(stderr, "D3D8: the scene is %ux%u for a %ux%u device, not a whole "
                    "factor of it; offscreen targets stay at the title's size\n",
                    state->width, state->height, pw, ph);
        d3d8_set_scene_scale(s);
    }

    return S_OK;
}

static HRESULT create_render_targets(D3D8DeviceState *state)
{
    RhiImageDesc depth_desc;
    HRESULT hr;

    {
        RhiImageDesc sd;

        /* An offscreen colour target the size of the scene, always, even
         * when that is the size the guest asked for. The swap chain
         * belongs to the window and the window can be any shape, so the
         * step that puts one on the other is where the picture is kept
         * from stretching -- and a path that only exists above scale 1 is
         * a path that is only right above scale 1. The cost when nothing
         * is scaled is one full-screen copy of a frame that was about to
         * be presented anyway.
         *
         * SHADER_RESOURCE because both the resolve and a title reading
         * back its own screen sample it. */
        memset(&sd, 0, sizeof sd);
        sd.type = RHI_IMAGE_2D;
        sd.width = state->width;
        sd.height = state->height;
        sd.depth = 1;
        sd.mip_levels = 1;
        sd.format = RHI_FORMAT_R8G8B8A8_UNORM;
        sd.samples = 1;
        sd.usage = RHI_USAGE_DEFAULT;
        sd.bind = RHI_BIND_RENDER_TARGET | RHI_BIND_SAMPLED;

        hr = E_FAIL;
        state->rhi_scene_image = rhi_image_create(&sd, NULL);
        if (state->rhi_scene_image)
            state->rhi_default_rtv = rhi_view_create(state->rhi_scene_image,
                                                     RHI_VIEW_RENDER_TARGET, NULL);
        if (state->rhi_default_rtv)
            state->rhi_scene_srv = rhi_view_create(state->rhi_scene_image,
                                                   RHI_VIEW_SAMPLED, NULL);
        if (state->rhi_scene_srv)
            hr = S_OK;
        if (FAILED(hr))
            fprintf(stderr, "D3D8 display: the %ux%u scene target could not be "
                    "made (0x%08lX); nothing will be drawn\n",
                    state->width, state->height, (unsigned long)(uint32_t)hr);
    }
    if (FAILED(hr)) return hr;

    /* Create depth stencil */
    memset(&depth_desc, 0, sizeof(depth_desc));
    depth_desc.type = RHI_IMAGE_2D;
    depth_desc.width = state->width;
    depth_desc.height = state->height;
    depth_desc.depth = 1;
    depth_desc.mip_levels = 1;
    depth_desc.format = RHI_FORMAT_D24_UNORM_S8_UINT;
    depth_desc.samples = 1;
    depth_desc.usage = RHI_USAGE_DEFAULT;
    /* Sampled as well where the backend can, as a shadow map is: a title
     * that reads its depth back as colour gets it through
     * xbox_D3D8CopyDepthToTexture (d3d8_depthcopy.c). Depth-only if not. */
    depth_desc.bind = RHI_BIND_DEPTH | RHI_BIND_SAMPLED;

    state->depth_image = rhi_image_create(&depth_desc, NULL);
    if (!state->depth_image) {
        depth_desc.bind = RHI_BIND_DEPTH;
        state->depth_image = rhi_image_create(&depth_desc, NULL);
    }
    if (!state->depth_image) return E_FAIL;

    state->depth_view = rhi_view_create(state->depth_image, RHI_VIEW_DEPTH, NULL);
    if (!state->depth_view) return E_FAIL;

    /* Bind default render targets */
    rhi_set_render_target(state->rhi_default_rtv, state->depth_view);

    return S_OK;
}

static void d3d8_init_default_states(D3D8DeviceState *state)
{
    /* Set Xbox D3D8 default render states */
    memset(state->render_states, 0, sizeof(state->render_states));
    state->render_states[D3DRS_ZENABLE]           = 1;
    state->render_states[D3DRS_FILLMODE]          = D3DFILL_SOLID;
    state->render_states[D3DRS_SHADEMODE]         = 2; /* D3DSHADE_GOURAUD */
    state->render_states[D3DRS_ZWRITEENABLE]      = TRUE;
    state->render_states[D3DRS_ALPHATESTENABLE]    = FALSE;
    state->render_states[D3DRS_SRCBLEND]          = D3DBLEND_ONE;
    state->render_states[D3DRS_DESTBLEND]         = D3DBLEND_ZERO;
    state->render_states[D3DRS_CULLMODE]          = D3DCULL_CCW;
    state->render_states[D3DRS_ZFUNC]             = D3DCMP_LESSEQUAL;
    state->render_states[D3DRS_ALPHAREF]          = 0;
    state->render_states[D3DRS_ALPHAFUNC]         = D3DCMP_ALWAYS;
    state->render_states[D3DRS_ALPHABLENDENABLE]   = FALSE;
    state->render_states[D3DRS_FOGENABLE]         = FALSE;
    state->render_states[D3DRS_STENCILENABLE]     = FALSE;
    state->render_states[D3DRS_COLORWRITEENABLE]  = 0x0F;
    /* Lit vertices take their diffuse and specular colours from the vertex
     * unless told otherwise: D3D's defaults, which a title that never sets
     * them is relying on. Zero (material) for all four drew Max Payne's
     * graphic novel under opaque covers. */
    state->render_states[D3DRS_COLORVERTEX]              = TRUE;
    state->render_states[D3DRS_DIFFUSEMATERIALSOURCE]    = 1;   /* D3DMCS_COLOR1 */
    state->render_states[D3DRS_SPECULARMATERIALSOURCE]   = 2;   /* D3DMCS_COLOR2 */
    state->render_states[D3DRS_AMBIENTMATERIALSOURCE]    = 0;   /* D3DMCS_MATERIAL */
    state->render_states[D3DRS_EMISSIVEMATERIALSOURCE]   = 0;

    /* Default viewport. In guest pixels, like every viewport a title sets
     * and reads back: the conversion to host pixels happens in
     * dev_SetViewport, and the initial host viewport is set explicitly at
     * the end of CreateDevice. */
    state->viewport.X = 0;
    state->viewport.Y = 0;
    state->viewport.Width = state->present_width;
    state->viewport.Height = state->present_height;
    state->viewport.MinZ = 0.0f;
    state->viewport.MaxZ = 1.0f;

    /* Default texture stage states, as D3D8 documents them: stage 0
     * modulates texture by diffuse, later stages are off, arguments are
     * TEXTURE then CURRENT, and each stage reads its own texcoord set.
     * They must be real values rather than 0: 0 is D3DTA_DIFFUSE, a valid
     * argument, so the pixel shader setup cannot treat 0 as "unset". */
    memset(state->tss, 0, sizeof(state->tss));
    for (int s = 0; s < MAX_TEXTURE_STAGES; s++) {
        state->tss[s][D3DTSS_COLOROP]       = s == 0 ? D3DTOP_MODULATE : D3DTOP_DISABLE;
        state->tss[s][D3DTSS_COLORARG1]     = D3DTA_TEXTURE;
        state->tss[s][D3DTSS_COLORARG2]     = D3DTA_CURRENT;
        state->tss[s][D3DTSS_ALPHAOP]       = s == 0 ? D3DTOP_SELECTARG1 : D3DTOP_DISABLE;
        state->tss[s][D3DTSS_ALPHAARG1]     = D3DTA_TEXTURE;
        state->tss[s][D3DTSS_ALPHAARG2]     = D3DTA_CURRENT;
        state->tss[s][D3DTSS_TEXCOORDINDEX] = (DWORD)s;
    }

    /* Identity matrices */
    for (int i = 0; i < MAX_TRANSFORMS; i++) {
        memset(&state->transforms[i], 0, sizeof(D3DMATRIX));
        state->transforms[i]._11 = 1.0f;
        state->transforms[i]._22 = 1.0f;
        state->transforms[i]._33 = 1.0f;
        state->transforms[i]._44 = 1.0f;
    }

    state->vertex_shader = 0;
    state->pixel_shader = 0;
    state->in_scene = FALSE;
}

/* ================================================================
 * IDirect3DDevice8 method implementations
 * ================================================================ */

static HRESULT __stdcall dev_QueryInterface(IDirect3DDevice8 *self, const IID *riid, void **ppv)
{
    (void)self; (void)riid; (void)ppv;
    return E_NOINTERFACE;
}

static ULONG __stdcall dev_AddRef(IDirect3DDevice8 *self)
{
    (void)self;
    return InterlockedIncrement(&g_device_state.ref_count);
}

static ULONG __stdcall dev_Release(IDirect3DDevice8 *self)
{
    (void)self;
    LONG ref = InterlockedDecrement(&g_device_state.ref_count);
    if (ref <= 0) {
        /* Cleanup subsystems first */
        up_ring_shutdown();
        d3d8_overlay_shutdown();
        d3d8_touch_shutdown();
        d3d8_clear_shutdown();
        d3d8_movie_shutdown();
        xbox_D3D8ScreenCopyShutdown();
        xbox_D3D8DepthCopyShutdown();
        d3d8_display_shutdown();
        d3d8_vsh_shutdown();
        d3d8_combiners_shutdown();
        d3d8_states_shutdown();
        d3d8_shaders_shutdown();

        /* Cleanup D3D11 resources */
        D3D8DeviceState *s = &g_device_state;
        if (g_cur_rt) { IDirect3DSurface8_Release(&g_cur_rt->iface); g_cur_rt = NULL; }
        if (g_cur_ds) { IDirect3DSurface8_Release(&g_cur_ds->iface); g_cur_ds = NULL; }
        if (g_auto_ds) { IDirect3DSurface8_Release(&g_auto_ds->iface); g_auto_ds = NULL; }
        interp_target_destroy();
        rhi_view_destroy(s->depth_view); s->depth_view = NULL;
        rhi_image_destroy(s->depth_image); s->depth_image = NULL;
        rhi_view_destroy(s->rhi_scene_srv); s->rhi_scene_srv = NULL;
        rhi_view_destroy(s->rhi_default_rtv); s->rhi_default_rtv = NULL;
        rhi_image_destroy(s->rhi_scene_image); s->rhi_scene_image = NULL;
        rhi_device_destroy();
        g_device_initialized = FALSE;
    }
    return (ULONG)ref;
}

static HRESULT __stdcall dev_GetDirect3D(IDirect3DDevice8 *self, IDirect3D8 **ppD3D8)
{
    (void)self; (void)ppD3D8;
    /* TODO: return the factory */
    return E_NOTIMPL;
}

static HRESULT __stdcall dev_GetDeviceCaps(IDirect3DDevice8 *self, void *pCaps)
{
    (void)self; (void)pCaps;
    /* TODO: fill with Xbox NV2A capabilities */
    return S_OK;
}

static HRESULT __stdcall dev_GetDisplayMode(IDirect3DDevice8 *self, void *pMode)
{
    (void)self; (void)pMode;
    return S_OK;
}

static HRESULT __stdcall dev_GetCreationParameters(IDirect3DDevice8 *self, void *pParams)
{
    (void)self; (void)pParams;
    return S_OK;
}

static HRESULT __stdcall dev_Reset(IDirect3DDevice8 *self, D3DPRESENT_PARAMETERS *pPP)
{
    (void)self; (void)pPP;
    /* TODO: resize swap chain */
    return S_OK;
}

static DWORD g_d3d_begin_count = 0;
static DWORD g_d3d_end_count = 0;
static DWORD g_d3d_clear_count = 0;
static DWORD g_d3d_draw_count = 0;
static DWORD g_d3d_settransform_count = 0;
static DWORD g_d3d_setrs_count = 0;
static DWORD g_d3d_settexture_count = 0;

static HRESULT __stdcall dev_Present(IDirect3DDevice8 *self, const RECT *src, const RECT *dst, HWND hWnd, void *pDirty)
{
    static DWORD frame_count = 0;
    static DWORD last_tick = 0;
    (void)self; (void)src; (void)dst; (void)hWnd; (void)pDirty;

    frame_count++;
    DWORD now = GetTickCount();
    if (last_tick == 0) last_tick = now;
    if (now - last_tick >= 2000) {
        fprintf(stderr, "  [D3D] %.1fs: %u present (%.1f fps), %u begin, %u end, "
                "%u clear, %u draw, %u xform, %u rs, %u tex\n",
                (now - last_tick) / 1000.0, frame_count,
                frame_count * 1000.0 / (now - last_tick),
                g_d3d_begin_count, g_d3d_end_count,
                g_d3d_clear_count, g_d3d_draw_count,
                g_d3d_settransform_count, g_d3d_setrs_count,
                g_d3d_settexture_count);
        fflush(stderr);
        frame_count = 0;
        g_d3d_begin_count = g_d3d_end_count = 0;
        g_d3d_clear_count = g_d3d_draw_count = 0;
        g_d3d_settransform_count = g_d3d_setrs_count = 0;
        g_d3d_settexture_count = 0;
        last_tick = now;
    }

    /* Pump Windows messages: the game's internal main loop drives rendering,
     * so our external message pump never runs. Process messages here to keep
     * the window responsive and handle input. */
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            ExitProcess(0);
        }
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    present_resolve();
    return (HRESULT)rhi_present(1);
}

static HRESULT __stdcall dev_GetBackBuffer(IDirect3DDevice8 *self, INT iBackBuffer, DWORD Type, IDirect3DSurface8 **ppSurface)
{
    (void)self; (void)iBackBuffer; (void)Type;

    if (!ppSurface) return E_INVALIDARG;

    /* The scene target, not the swap chain: that is what every draw went
     * to, and its size is the one the rest of the device reports. */
    if (!g_device_state.rhi_scene_image) return E_FAIL;

    *ppSurface = d3d8_surface_create(g_device_state.rhi_scene_image, 0, 0,
                                     g_device_state.width,
                                     g_device_state.height,
                                     D3DFMT_X8R8G8B8,
                                     D3DPOOL_DEFAULT, 0,
                                     D3DMULTISAMPLE_NONE, NULL, 0);
    return *ppSurface ? S_OK : E_OUTOFMEMORY;
}

static HRESULT __stdcall dev_BeginScene(IDirect3DDevice8 *self)
{
    (void)self;
    g_device_state.in_scene = TRUE;
    g_d3d_begin_count++;
    return S_OK;
}

static HRESULT __stdcall dev_EndScene(IDirect3DDevice8 *self)
{
    (void)self;
    g_device_state.in_scene = FALSE;
    g_d3d_end_count++;
    return S_OK;
}

/* Clear's rectangles in the target's host pixels, clipped to it. TRUE when
 * the clear is the whole target after all: no rectangles, or one that covers
 * it -- which is the native clear's fast path. */
#define CLEAR_MAX_RECTS 64
static BOOL clear_rects_to_host(DWORD count, const D3DRECT *rects, UINT w, UINT h,
                                RhiRect *out, UINT *n_out)
{
    float sx = rt_scale_x(), sy = rt_scale_y();
    DWORD i;
    UINT n = 0;

    *n_out = 0;
    if (!count || !rects)
        return TRUE;
    for (i = 0; i < count && n < CLEAR_MAX_RECTS; i++) {
        RhiRect r;

        r.left   = (int32_t)((float)rects[i].x1 * sx);
        r.top    = (int32_t)((float)rects[i].y1 * sy);
        r.right  = (int32_t)((float)rects[i].x2 * sx);
        r.bottom = (int32_t)((float)rects[i].y2 * sy);
        if (r.left < 0) r.left = 0;
        if (r.top < 0) r.top = 0;
        if (r.right > (int32_t)w) r.right = (int32_t)w;
        if (r.bottom > (int32_t)h) r.bottom = (int32_t)h;
        if (r.right <= r.left || r.bottom <= r.top)
            continue;                   /* nothing of it is on the target */
        if (r.left == 0 && r.top == 0 && r.right == (int32_t)w && r.bottom == (int32_t)h)
            return TRUE;                /* one of them is the whole target */
        out[n++] = r;
    }
    *n_out = n;
    return FALSE;
}

/* Per-channel clears, as the title asks (xbox_D3D8SetClearChannels, d3d8_xbox.h);
 * RECOMP_CLEAR_CHANNELS=0/1 wins. */
static int g_clear_channels_title;
void xbox_D3D8SetClearChannels(int on)
{
    g_clear_channels_title = on != 0;
}
static int clear_channels_on(void)
{
    static int env = -2;
    if (env == -2) {
        const char *e = getenv("RECOMP_CLEAR_CHANNELS");
        env = e && *e ? (atoi(e) != 0) : -1;
    }
    return env >= 0 ? env : g_clear_channels_title;
}

static HRESULT __stdcall dev_Clear(IDirect3DDevice8 *self, DWORD Count, const D3DRECT *pRects, DWORD Flags, D3DCOLOR Color, float Z, DWORD Stencil)
{
    if (!clear_channels_on())
        Flags &= ~(DWORD)(D3DCLEAR_ONLY_R | D3DCLEAR_ONLY_G | D3DCLEAR_ONLY_B | D3DCLEAR_ONLY_A);
    RhiRect host_rects[CLEAR_MAX_RECTS];
    UINT n_rects = 0, target_w, target_h;
    float clear_color[4] = {
        ((Color >> 16) & 0xFF) / 255.0f,  /* R */
        ((Color >>  8) & 0xFF) / 255.0f,  /* G */
        ((Color >>  0) & 0xFF) / 255.0f,  /* B */
        ((Color >> 24) & 0xFF) / 255.0f,  /* A */
    };
    (void)self;
    g_d3d_clear_count++;

    /* Clear the currently bound targets. With no depth surface bound there
     * is no depth to clear (SetRenderTarget). */
    RhiView *rtv = g_cur_rt ? g_cur_rt->rtv : g_device_state.rhi_default_rtv;
    RhiView *dsv = g_cur_ds ? g_cur_ds->dsv : NULL;

    /* With rectangles, only those parts of the target, in its own pixels
     * and whatever the viewport and the scissor say (d3d8_clear.c). A
     * rectangle that is the whole target, or none at all, is the native
     * clear below. */
    target_w = g_cur_rt ? g_cur_rt->width * (g_cur_rt->host_scale > 1 ? g_cur_rt->host_scale : 1)
                        : g_device_state.width;
    target_h = g_cur_rt ? g_cur_rt->height * (g_cur_rt->host_scale > 1 ? g_cur_rt->host_scale : 1)
                        : g_device_state.height;
    /* The colour channels it clears: all four, or only those of an Xbox
     * per-channel clear (D3DCLEAR_ONLY_R..A), which only the rectangle pass
     * can do -- so such a clear of the whole target goes there too. */
    uint32_t color_mask = !(Flags & D3DCLEAR_TARGET) ? 0u
                        : (Flags & 0xF0u) ? (uint32_t)((Flags >> 4) & 0xFu) : (uint32_t)RHI_WRITE_ALL;
    BOOL whole = clear_rects_to_host(Count, pRects, target_w, target_h, host_rects, &n_rects);
    if (whole && color_mask && color_mask != RHI_WRITE_ALL) {
        host_rects[0].left = host_rects[0].top = 0;
        host_rects[0].right = (int32_t)target_w;
        host_rects[0].bottom = (int32_t)target_h;
        n_rects = 1;
        whole = FALSE;
    }
    if (!whole) {
        /* A depth-only rectangle belongs to the 3D viewport it was worked
         * out for (Max Payne clears a portal's rectangle before drawing
         * through it), so under the vertical zoom it grows with that
         * viewport. One that clears colour is the title painting the
         * screen -- letterbox bars -- and stays where it was put. */
        if (!(Flags & D3DCLEAR_TARGET) && g_3d_vzoom != 1.0f && !g_cur_rt &&
            d3d8_display_wide_now()) {
            float cy = (float)target_h * 0.5f;
            UINT i;

            for (i = 0; i < n_rects; i++) {
                float t = cy + ((float)host_rects[i].top - cy) * g_3d_vzoom;
                float b = cy + ((float)host_rects[i].bottom - cy) * g_3d_vzoom;

                host_rects[i].top = t < 0.0f ? 0 : (int32_t)t;
                host_rects[i].bottom = b > (float)target_h ? (int32_t)target_h
                                                           : (int32_t)(b + 0.999f);
            }
        }
        if (n_rects &&
            d3d8_clear_rects(rtv, dsv, target_w, target_h, host_rects, n_rects,
                             color_mask, (Flags & D3DCLEAR_ZBUFFER) != 0,
                             (Flags & D3DCLEAR_STENCIL) != 0, clear_color, Z,
                             (uint8_t)Stencil) != 0) {
            static int said;
            if (!said++)
                fprintf(stderr, "D3D8: a Clear with rectangles could not be drawn; "
                        "it is not applied\n");
        }
        return S_OK;
    }

    if ((Flags & D3DCLEAR_TARGET) && rtv)
        rhi_clear_color(rtv, clear_color);

    if ((Flags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL)) && dsv) {
        uint32_t clear_flags = 0;
        if (Flags & D3DCLEAR_ZBUFFER) clear_flags |= RHI_CLEAR_DEPTH;
        if (Flags & D3DCLEAR_STENCIL) clear_flags |= RHI_CLEAR_STENCIL;

        rhi_clear_depth(dsv, clear_flags, Z, (uint8_t)Stencil);
        if ((Flags & D3DCLEAR_ZBUFFER) && g_cur_ds == g_auto_ds)
            g_wbuffer.valid = 0;
    }

    return S_OK;
}

static HRESULT __stdcall dev_SetTransform(IDirect3DDevice8 *self, D3DTRANSFORMSTATETYPE State, const D3DMATRIX *pMatrix)
{
    (void)self;
    g_d3d_settransform_count++;
    if ((DWORD)State < MAX_TRANSFORMS && pMatrix) {
        g_device_state.transforms[(DWORD)State] = *pMatrix;
    }
    return S_OK;
}

static HRESULT __stdcall dev_GetTransform(IDirect3DDevice8 *self, D3DTRANSFORMSTATETYPE State, D3DMATRIX *pMatrix)
{
    (void)self;
    if ((DWORD)State < MAX_TRANSFORMS && pMatrix) {
        *pMatrix = g_device_state.transforms[(DWORD)State];
    }
    return S_OK;
}

static HRESULT __stdcall dev_SetRenderState(IDirect3DDevice8 *self, D3DRENDERSTATETYPE State, DWORD Value)
{
    (void)self;
    g_d3d_setrs_count++;
    if ((DWORD)State < MAX_RENDER_STATES) {
        g_device_state.render_states[(DWORD)State] = Value;
    }
    /* Mark combiner state dirty if any PS register combiner state changed */
    if ((DWORD)State >= D3DRS_PSFINALCOMBINERCONSTANT0 && (DWORD)State <= D3DRS_PSINPUTTEXTURE) {
        d3d8_combiners_mark_dirty();
    }
    return S_OK;
}

static HRESULT __stdcall dev_GetRenderState(IDirect3DDevice8 *self, D3DRENDERSTATETYPE State, DWORD *pValue)
{
    (void)self;
    if ((DWORD)State < MAX_RENDER_STATES && pValue) {
        *pValue = g_device_state.render_states[(DWORD)State];
    }
    return S_OK;
}

static HRESULT __stdcall dev_SetTextureStageState(IDirect3DDevice8 *self, DWORD Stage, D3DTEXTURESTAGESTATETYPE Type, DWORD Value)
{
    (void)self;
    if (Stage < MAX_TEXTURE_STAGES && (DWORD)Type < MAX_TSS_STATES) {
        g_device_state.tss[Stage][(DWORD)Type] = Value;
    }
    return S_OK;
}

static HRESULT __stdcall dev_GetTextureStageState(IDirect3DDevice8 *self, DWORD Stage, D3DTEXTURESTAGESTATETYPE Type, DWORD *pValue)
{
    (void)self;
    if (Stage < MAX_TEXTURE_STAGES && (DWORD)Type < MAX_TSS_STATES && pValue) {
        *pValue = g_device_state.tss[Stage][(DWORD)Type];
    }
    return S_OK;
}

/* What an empty stage samples: opaque white, so a register combiner that
 * reads the stage's texture register gets white, as the HLE's own
 * placeholder gave it before the device knew the stage was empty. The
 * fixed-function path does not sample it at all: a stage with no texture
 * that reads D3DTA_TEXTURE is disabled there (d3d8_shaders.c). */
static RhiView *empty_stage_view(void)
{
    static RhiView *view;
    static int tried;
    RhiImageDesc d;
    RhiSubresourceData init;
    RhiViewDesc vd;
    RhiImage *img;
    static const uint32_t white = 0xFFFFFFFFu;

    if (view || tried || !rhi_device_ready())
        return view;
    tried = 1;
    memset(&d, 0, sizeof d);
    d.type = RHI_IMAGE_2D;
    d.width = d.height = d.depth = d.mip_levels = d.samples = 1;
    d.format = RHI_FORMAT_B8G8R8A8_UNORM;
    d.bind = RHI_BIND_SAMPLED;
    init.data = &white;
    init.row_pitch = init.slice_pitch = 4;
    if (!(img = rhi_image_create(&d, &init)))
        return NULL;
    memset(&vd, 0, sizeof vd);
    vd.dim = RHI_VIEW_DIM_2D;
    vd.mip_count = vd.layer_count = 1;
    view = rhi_view_create(img, RHI_VIEW_SAMPLED, &vd);
    rhi_image_destroy(img);             /* the view holds it */
    return view;
}

static HRESULT __stdcall dev_SetTexture(IDirect3DDevice8 *self, DWORD Stage, IDirect3DBaseTexture8 *pTexture)
{
    (void)self;
    g_d3d_settexture_count++;
    if (Stage >= 4) return E_INVALIDARG;
    g_cur_textures[Stage] = pTexture;

    /* Bind SRV to pixel shader */
    if (pTexture) {
        RhiView *srv = d3d8_base_srv(pTexture);
        /* P8 textures bake a palette; record which stage palette they use
         * so SetPalette can re-bake them later. */
        if (d3d8_format_is_palettized(d3d8_base_format(pTexture)))
            d3d8_base_set_palette(pTexture, Stage);
        if (srv)
            rhi_set_textures(Stage, 1, &srv);
        /* Mark texture stage as active */
        if (g_device_state.tss[Stage][D3DTSS_COLOROP] == D3DTOP_DISABLE)
            g_device_state.tss[Stage][D3DTSS_COLOROP] = D3DTOP_MODULATE;
    } else {
        /* An empty stage. Its COLOROP is left as the title set it: whether
         * the stage takes part is decided per draw, from what it reads
         * (d3d8_shaders.c), not by overwriting the title's state here. */
        RhiView *empty = empty_stage_view();
        rhi_set_textures(Stage, 1, &empty);
    }
    return S_OK;
}

static HRESULT __stdcall dev_GetTexture(IDirect3DDevice8 *self, DWORD Stage, IDirect3DBaseTexture8 **ppTexture)
{
    (void)self;
    if (!ppTexture || Stage >= MAX_TEXTURE_STAGES) return E_INVALIDARG;
    *ppTexture = g_cur_textures[Stage];
    if (*ppTexture) IDirect3DBaseTexture8_AddRef(*ppTexture);
    return S_OK;
}

static HRESULT __stdcall dev_SetStreamSource(IDirect3DDevice8 *self, UINT StreamNumber, IDirect3DVertexBuffer8 *pStreamData, UINT Stride)
{
    (void)self;
    if (StreamNumber != 0) return S_OK; /* Only stream 0 supported */
    g_cur_vb = pStreamData;
    g_cur_vb_stride = Stride;

    if (pStreamData) {
        D3D8VertexBuffer *vb = (D3D8VertexBuffer *)pStreamData;
        rhi_set_vertex_buffer(0, vb->buffer, Stride, 0);
    }
    return S_OK;
}

static HRESULT __stdcall dev_GetStreamSource(IDirect3DDevice8 *self, UINT StreamNumber, IDirect3DVertexBuffer8 **ppStreamData, UINT *pStride)
{
    (void)self;
    if (!ppStreamData || StreamNumber != 0) return E_INVALIDARG;
    *ppStreamData = g_cur_vb;
    if (*ppStreamData) (*ppStreamData)->lpVtbl->AddRef(*ppStreamData);
    if (pStride) *pStride = g_cur_vb_stride;
    return S_OK;
}

static HRESULT __stdcall dev_SetIndices(IDirect3DDevice8 *self, IDirect3DIndexBuffer8 *pIndexData, UINT BaseVertexIndex)
{
    (void)self;
    g_cur_ib = pIndexData;
    g_cur_ib_base_vertex = BaseVertexIndex;

    if (pIndexData) {
        D3D8IndexBuffer *ib = (D3D8IndexBuffer *)pIndexData;
        rhi_set_index_buffer(ib->buffer, ib->format == D3DFMT_INDEX32 ? 32 : 16, 0);
    }
    return S_OK;
}

static HRESULT __stdcall dev_GetIndices(IDirect3DDevice8 *self, IDirect3DIndexBuffer8 **ppIndexData, UINT *pBaseVertexIndex)
{
    (void)self;
    if (!ppIndexData) return E_INVALIDARG;
    *ppIndexData = g_cur_ib;
    if (*ppIndexData) (*ppIndexData)->lpVtbl->AddRef(*ppIndexData);
    if (pBaseVertexIndex) *pBaseVertexIndex = g_cur_ib_base_vertex;
    return S_OK;
}

/* Primitives seen, points and the rest (counted where each draw is sized, so
 * more than once a draw): hle_d3d8.c's visibility tests read whether a test
 * drew only points, which stay one host pixel at any scale. */
volatile unsigned long g_d3d8_prims_points, g_d3d8_prims_other;

static uint32_t map_primitive_type(D3DPRIMITIVETYPE pt, UINT count, UINT *out_count)
{
    if (pt == D3DPT_POINTLIST)
        g_d3d8_prims_points++;
    else
        g_d3d8_prims_other++;
    /* Lines and points are one host pixel across whatever the scale, so a
     * title that draws them comes out thinner as RECOMP_RES_SCALE rises:
     * said once each, so a log shows whether it does. */
    if (pt == D3DPT_LINELIST || pt == D3DPT_LINESTRIP || pt == D3DPT_POINTLIST) {
        static int said[3];
        int k = pt == D3DPT_POINTLIST ? 0 : pt == D3DPT_LINELIST ? 1 : 2;

        if (!said[k]++)
            fprintf(stderr, "D3D8: the title draws %s (first: %u primitives, %s target)\n",
                    k == 0 ? "points" : k == 1 ? "line lists" : "line strips", count,
                    g_cur_rt ? "an offscreen" : "the screen");
        if (k == 0 && said[0] <= 4) {
            const DWORD *rs = g_device_state.render_states;
            float size, mn, mx, a, b, c;
            UINT tw = 0, th = 0;

            memcpy(&size, &rs[D3DRS_POINTSIZE], 4);
            memcpy(&mn, &rs[D3DRS_POINTSIZE_MIN], 4);
            memcpy(&mx, &rs[D3DRS_POINTSIZE_MAX], 4);
            memcpy(&a, &rs[D3DRS_POINTSCALE_A], 4);
            memcpy(&b, &rs[D3DRS_POINTSCALE_B], 4);
            memcpy(&c, &rs[D3DRS_POINTSCALE_C], 4);
            if (g_cur_textures[0])
                d3d8_base_size(g_cur_textures[0], &tw, &th);
            fprintf(stderr, "D3D8:   points %u: size %g (min %g max %g), sprite %lu, scale %lu "
                    "(%g %g %g), stage 0 texture %ux%u, %s shader 0x%lX, tick %u\n", count, size,
                    mn, mx, (unsigned long)rs[D3DRS_POINTSPRITEENABLE],
                    (unsigned long)rs[D3DRS_POINTSCALEENABLE], a, b, c, tw, th,
                    g_device_state.vertex_shader & 1 ? "FVF" : "vertex",
                    (unsigned long)g_device_state.vertex_shader,
                    g_tick_source ? g_tick_source() : 0u);
        }
    }
    switch (pt) {
    case D3DPT_TRIANGLELIST:  *out_count = count * 3; return RHI_TOPOLOGY_TRIANGLES;
    case D3DPT_TRIANGLESTRIP: *out_count = count + 2; return RHI_TOPOLOGY_TRIANGLE_STRIP;
    case D3DPT_TRIANGLEFAN:   *out_count = count * 3; return RHI_TOPOLOGY_TRIANGLES;
    case D3DPT_LINELIST:      *out_count = count * 2; return RHI_TOPOLOGY_LINES;
    case D3DPT_LINESTRIP:     *out_count = count + 1; return RHI_TOPOLOGY_LINE_STRIP;
    case D3DPT_POINTLIST:     *out_count = count;     return RHI_TOPOLOGY_POINTS;
    case D3DPT_QUADLIST:      *out_count = count * 6; return RHI_TOPOLOGY_TRIANGLES;
    default:                  *out_count = 0;          return RHI_TOPOLOGY_UNDEFINED;
    }
}

/* ================================================================
 * Triangle fan / quad list → triangle list conversion
 *
 * D3D11 doesn't support triangle fans or quad lists.
 * Convert vertex data in-place to triangle list.
 * Returns malloc'd buffer (caller must free) or NULL if no conversion needed.
 * ================================================================ */

static void *convert_fan_or_quad(D3DPRIMITIVETYPE pt, const void *src,
                                  UINT prim_count, UINT stride,
                                  UINT *out_vertex_count)
{
    BYTE *dst;
    const BYTE *s = (const BYTE *)src;
    UINT i;

    if (pt == D3DPT_TRIANGLEFAN) {
        /* Fan: vertex 0 is the hub, each triangle is (0, i+1, i+2) */
        UINT tri_verts = prim_count * 3;
        dst = (BYTE *)malloc(tri_verts * stride);
        if (!dst) return NULL;

        for (i = 0; i < prim_count; i++) {
            memcpy(dst + (i * 3 + 0) * stride, s, stride);                      /* v0 (hub) */
            memcpy(dst + (i * 3 + 1) * stride, s + (i + 1) * stride, stride);   /* v[i+1] */
            memcpy(dst + (i * 3 + 2) * stride, s + (i + 2) * stride, stride);   /* v[i+2] */
        }
        *out_vertex_count = tri_verts;
        return dst;
    }

    if (pt == D3DPT_QUADLIST) {
        /* Quad list: each quad (v0,v1,v2,v3) → 2 triangles (v0,v1,v2), (v0,v2,v3) */
        UINT tri_verts = prim_count * 6;
        dst = (BYTE *)malloc(tri_verts * stride);
        if (!dst) return NULL;

        for (i = 0; i < prim_count; i++) {
            const BYTE *q = s + i * 4 * stride;
            memcpy(dst + (i * 6 + 0) * stride, q + 0 * stride, stride);  /* v0 */
            memcpy(dst + (i * 6 + 1) * stride, q + 1 * stride, stride);  /* v1 */
            memcpy(dst + (i * 6 + 2) * stride, q + 2 * stride, stride);  /* v2 */
            memcpy(dst + (i * 6 + 3) * stride, q + 0 * stride, stride);  /* v0 */
            memcpy(dst + (i * 6 + 4) * stride, q + 2 * stride, stride);  /* v2 */
            memcpy(dst + (i * 6 + 5) * stride, q + 3 * stride, stride);  /* v3 */
        }
        *out_vertex_count = tri_verts;
        return dst;
    }

    return NULL; /* no conversion needed */
}

/* ================================================================
 * DrawPrimitiveUP ring buffers
 *
 * Instead of creating and destroying a D3D11 buffer on every UP draw,
 * append into a persistent dynamic buffer with the discard /
 * no-overwrite discipline: NO_OVERWRITE while there is room, DISCARD
 * at the wrap, which renames the buffer underneath draws already
 * submitted so they keep their data. One ring holds vertices, one
 * holds indices; the indexed draw used to create and release two
 * immutable buffers per call, ~700 a frame in TimeSplitters 2's level.
 * ================================================================ */

#define UP_RING_BUFFER_SIZE (4 * 1024 * 1024)  /* 4MB per ring */

typedef struct UpRing {
    RhiBuffer *buffer;
    UINT       offset;
    UINT       bind;      /* RHI_BIND_VERTEX or RHI_BIND_INDEX */
    UINT       wraps;     /* how often the ring started over */
} UpRing;

static UpRing g_up_vertex_ring = { NULL, 0, RHI_BIND_VERTEX, 0 };
static UpRing g_up_index_ring  = { NULL, 0, RHI_BIND_INDEX, 0 };

static HRESULT up_ring_init(UpRing *ring)
{
    RhiBufferDesc bd;
    memset(&bd, 0, sizeof(bd));
    bd.size = UP_RING_BUFFER_SIZE;
    bd.usage = RHI_USAGE_DYNAMIC;
    bd.bind = ring->bind;
    bd.cpu_access = RHI_CPU_WRITE;
    ring->buffer = rhi_buffer_create(&bd, NULL);
    return ring->buffer ? S_OK : E_FAIL;
}

static void up_ring_release(UpRing *ring)
{
    rhi_buffer_destroy(ring->buffer);
    ring->buffer = NULL;
    ring->offset = 0;
}

static void up_ring_shutdown(void)
{
    up_ring_release(&g_up_vertex_ring);
    up_ring_release(&g_up_index_ring);
}

/* Append data to a ring, returns its byte offset. Returns (UINT)-1 on failure. */
static UINT up_ring_upload(UpRing *ring, const void *data, UINT size)
{
    void *mapped;
    uint32_t map_type;
    UINT offset;

    if (!ring->buffer) {
        if (FAILED(up_ring_init(ring))) return (UINT)-1;
    }

    if (size > UP_RING_BUFFER_SIZE) return (UINT)-1;

    /* Wrap around if not enough space */
    if (ring->offset + size > UP_RING_BUFFER_SIZE) {
        ring->offset = 0;
        ring->wraps++;
        map_type = RHI_MAP_WRITE_DISCARD;
    } else {
        map_type = RHI_MAP_WRITE_NO_OVERWRITE;
    }

    mapped = rhi_buffer_map(ring->buffer, map_type);
    if (!mapped) return (UINT)-1;

    offset = ring->offset;
    memcpy((BYTE *)mapped + offset, data, size);

    rhi_buffer_unmap(ring->buffer);

    ring->offset = (offset + size + 15) & ~15;  /* 16-byte align */
    return offset;
}

/* RECOMP_D3D8_STAGE0_PROBE=<n>: the host image bound at texture stage 0
 * for the n-th draw since the device was made, read back and written as
 * stage0_draw<n>.bmp in the working directory. It reads what the GPU will
 * sample, through rhi_image_readback, so the same probe run under two
 * backends says whether they were given the same texels -- the question
 * that separates an upload fault from a sampling or shading one. */
static void stage0_probe(void)
{
    static long want = -2, n;
    RhiImage *img;
    RhiImageDesc d;
    uint8_t *px;
    char path[64];
    FILE *f;

    if (want == -2) {
        const char *v = getenv("RECOMP_D3D8_STAGE0_PROBE");
        want = (v && *v) ? atol(v) : -1;
    }
    if (want < 0 || n++ != want)
        return;
    img = g_cur_textures[0] ? d3d8_base_resource(g_cur_textures[0]) : NULL;
    if (!img) {
        fprintf(stderr, "D3D8 stage 0 probe: draw %ld has no texture at stage 0\n", want);
        return;
    }
    rhi_image_get_desc(img, &d);
    if (d.type != RHI_IMAGE_2D || rhi_format_row_pitch(d.format, d.width) != d.width * 4u) {
        fprintf(stderr, "D3D8 stage 0 probe: draw %ld's texture is format %u; only 32-bit "
                "2D images are written\n", want, (unsigned)d.format);
        return;
    }
    px = (uint8_t *)malloc((size_t)d.width * d.height * 4u);
    if (!px || rhi_image_readback(img, 0, px, d.width * 4u) != 0) {
        free(px);
        return;
    }
    snprintf(path, sizeof path, "stage0_draw%ld.bmp", want);
    if ((f = fopen(path, "wb")) != NULL) {
        uint8_t hdr[54];
        UINT y, x;
        memset(hdr, 0, sizeof hdr);
        hdr[0] = 'B'; hdr[1] = 'M';
        *(uint32_t *)(hdr + 2) = 54u + d.width * d.height * 4u;
        *(uint32_t *)(hdr + 10) = 54;
        *(uint32_t *)(hdr + 14) = 40;
        *(int32_t *)(hdr + 18) = (int32_t)d.width;
        *(int32_t *)(hdr + 22) = (int32_t)d.height;
        *(uint16_t *)(hdr + 26) = 1;
        *(uint16_t *)(hdr + 28) = 32;
        fwrite(hdr, 1, sizeof hdr, f);
        for (y = d.height; y-- > 0; )           /* bottom-up; the bytes as the image holds them */
            for (x = 0; x < d.width; x++)
                fwrite(px + ((size_t)y * d.width + x) * 4u, 1, 4, f);
        fclose(f);
        fprintf(stderr, "D3D8 stage 0 probe: draw %ld, %ux%u format %u, written to %s\n",
                want, d.width, d.height, (unsigned)d.format, path);
    }
    free(px);
}

/* A draw that samples the render target it is drawing into.
 *
 * The NV2A allows it, and titles use it for a full-screen pass that reads
 * each pixel and writes it back changed: BLiNX renders its shadow volumes
 * into the scene's alpha channel, then draws one quad over the scene with
 * the scene itself bound at stage 0 to darken what the volumes marked.
 * D3D11 does not: a view of the bound render target is dropped as a shader
 * input (rebind_stage_srvs clears it on purpose, so the stage is not left
 * pointing at it), and the stage reads zeros -- so the quad wrote black over
 * the whole level, every frame, and only what was drawn after it showed.
 *
 * Each pixel of such a pass reads only its own texel, so the target as it
 * stood before the draw is exactly what the hardware reads. Copy it into a
 * scratch image of the same size and format and bind that for this draw.
 * A target that is a level other than 0, or a format the copy refuses, is
 * left as it was. */
static struct {
    RhiImage     *img;
    RhiView      *srv;
    RhiImageDesc  desc;
} g_feedback;
static unsigned long g_feedback_copies;

static int feedback_scratch(RhiImage *target)
{
    RhiImageDesc d;
    RhiViewDesc vd;

    rhi_image_get_desc(target, &d);
    if (d.type != RHI_IMAGE_2D || (d.samples && d.samples > 1) || d.cube)
        return 0;
    if (g_feedback.img && g_feedback.desc.width == d.width &&
        g_feedback.desc.height == d.height && g_feedback.desc.format == d.format)
        return 1;
    if (g_feedback.srv) rhi_view_destroy(g_feedback.srv);
    if (g_feedback.img) rhi_image_destroy(g_feedback.img);
    g_feedback.srv = NULL;
    g_feedback.img = NULL;
    g_feedback.desc = d;
    d.depth = 1;
    d.mip_levels = 1;
    d.samples = 1;
    d.sample_quality = 0;
    d.usage = 0;
    d.cpu_access = 0;
    d.bind = RHI_BIND_SAMPLED;
    if (!(g_feedback.img = rhi_image_create(&d, NULL)))
        return 0;
    memset(&vd, 0, sizeof vd);
    vd.dim = RHI_VIEW_DIM_2D;
    vd.mip_count = 1;
    vd.layer_count = 1;
    g_feedback.srv = rhi_view_create(g_feedback.img, RHI_VIEW_SAMPLED, &vd);
    if (!g_feedback.srv) {
        rhi_image_destroy(g_feedback.img);
        g_feedback.img = NULL;
        return 0;
    }
    return 1;
}

/* What the point list being drawn adds to its depth (offset_points). */
static float g_point_depth_offset;

/* The polygon offset of a point list (Xbox D3DRS_POINTOFFSETENABLE). A host's
 * depth bias is for triangles -- D3D11 says points never get it -- so the
 * viewport's depth range moves instead, for these draws only. A point has no
 * slope, which leaves the bias, in steps of a 24-bit depth buffer.
 * TimeSplitters 2 draws the points that test whether a light shows at
 * (-100, -100). */
static void offset_points(uint32_t topology)
{
    const DWORD *rs = g_device_state.render_states;
    float offset = 0.0f;

    if (topology == RHI_TOPOLOGY_POINTS && rs[D3DRS_POINTOFFSETENABLE]) {
        memcpy(&offset, &rs[D3DRS_DEPTHBIAS], 4);
        offset *= d3d8_depth_bias_scale() / 16777216.0f;
    }
    if (offset != g_point_depth_offset) {
        g_point_depth_offset = offset;
        apply_host_viewport();
    }
}

/* Bind the copy on every stage that holds the current target. Returns the
 * stages it bound, for feedback_end. */
static DWORD feedback_begin(void)
{
    RhiImage *target = g_cur_rt ? g_cur_rt->image : NULL;
    DWORD stage, mask = 0;

    if (!target || g_cur_rt->subresource != 0)
        return 0;
    for (stage = 0; stage < MAX_TEXTURE_STAGES; stage++) {
        if (!g_cur_textures[stage] || d3d8_base_resource(g_cur_textures[stage]) != target)
            continue;
        if (!mask) {
            if (!feedback_scratch(target) || rhi_image_copy(g_feedback.img, target) != 0) {
                static int said;
                if (!said++)
                    fprintf(stderr, "D3D8: a draw samples its own render target and the "
                            "target could not be copied; that stage reads black\n");
                return 0;
            }
            if (!g_feedback_copies++)
                fprintf(stderr, "D3D8: a draw samples its own render target (stage %lu); "
                        "it reads a copy taken just before the draw\n", (unsigned long)stage);
        }
        rhi_set_textures(stage, 1, &g_feedback.srv);
        mask |= 1u << stage;
    }
    return mask;
}

/* Back to what rebind_stage_srvs leaves for a stage holding the target:
 * nothing bound, which is all D3D11 allows while it is the target. */
static void feedback_end(DWORD mask)
{
    DWORD stage;

    for (stage = 0; mask; stage++, mask >>= 1)
        if (mask & 1u) {
            RhiView *none = NULL;
            rhi_set_textures(stage, 1, &none);
        }
}

static HRESULT __stdcall dev_DrawPrimitive(IDirect3DDevice8 *self, D3DPRIMITIVETYPE PrimitiveType, UINT StartVertex, UINT PrimitiveCount)
{
    (void)self;
    g_d3d_draw_count++;
    uint32_t topology;
    UINT vertex_count;

    topology = map_primitive_type(PrimitiveType, PrimitiveCount, &vertex_count);
    if (vertex_count == 0) return E_INVALIDARG;

    /* Prepare pipeline: shaders, input layout, constant buffers, render states */
    d3d8_shaders_prepare_draw(g_device_state.vertex_shader);  /* VS, then the combiner PS or the fixed-function one */
    d3d8_states_apply();
    offset_points(topology);

    rhi_set_topology(topology);
    stage0_probe();
    {
        DWORD fb = feedback_begin();
        rhi_draw(vertex_count, StartVertex);
        feedback_end(fb);
    }
    return S_OK;
}

static HRESULT __stdcall dev_DrawIndexedPrimitive(IDirect3DDevice8 *self, D3DPRIMITIVETYPE PrimitiveType, UINT MinVertexIndex, UINT NumVertices, UINT StartIndex, UINT PrimitiveCount)
{
    (void)self; (void)MinVertexIndex; (void)NumVertices;
    g_d3d_draw_count++;
    uint32_t topology;
    UINT index_count;

    topology = map_primitive_type(PrimitiveType, PrimitiveCount, &index_count);
    if (index_count == 0) return E_INVALIDARG;

    /* Vertex shader: try programmable VS first, fall back to FVF fixed-function */
    d3d8_shaders_prepare_draw(g_device_state.vertex_shader);  /* VS, then the combiner PS or the fixed-function one */
    d3d8_states_apply();
    offset_points(topology);

    rhi_set_topology(topology);
    stage0_probe();
    {
        DWORD fb = feedback_begin();
        rhi_draw_indexed(index_count, StartIndex, (int32_t)g_cur_ib_base_vertex);
        feedback_end(fb);
    }
    return S_OK;
}

UINT d3d8_up_vertices_read(D3DPRIMITIVETYPE type, UINT prims)
{
    UINT n;

    map_primitive_type(type, prims, &n);
    if (!n)
        return 0;
    /* map_primitive_type counts what is drawn; fans and quads are expanded
     * from fewer caller vertices (convert_fan_or_quad). */
    if (type == D3DPT_TRIANGLEFAN)
        return prims + 2;
    if (type == D3DPT_QUADLIST)
        return prims * 4;
    return n;
}

UINT d3d8_up_indices_read(D3DPRIMITIVETYPE type, UINT prims)
{
    UINT n;

    /* The indexed draw converts nothing: it reads what it draws. */
    map_primitive_type(type, prims, &n);
    return n;
}

/*
 * post_soften (RECOMP_POST_SOFTEN): the soften pass titles of this era end
 * their frames with -- a copy of the screen blended back over it shifted by
 * a pixel or two (TimeSplitters 2: 25% of the frame, one pixel down) --
 * made for a television, at the console's 640x480. At a higher internal
 * resolution the shift is still a console pixel, five screen pixels at 5x,
 * and the whole picture looked smeared.
 *
 *   sharp    (default) the shift scaled to one screen pixel: the same
 *            softening, at the resolution drawn
 *   console  as the title draws it
 *   off      the pass left out
 *
 * The pass is known by what it does: a quad over the whole viewport whose
 * texture is a copy of the screen (D3D8Texture.screen_copy), whose vertices
 * all sit the same small shift (at most 2.5 pixels, not none) from where
 * they sample. Only draws through a vertex program with a declaration that
 * names a float position at the start of the vertex and one float2
 * coordinate.
 */
static int g_post_soften = -1;

/* d3d8_xbox.h: from the in-game menu, at once. 0 console, 1 sharp, 2 off. */
void xbox_D3D8SetPostSoften(int mode)
{
    g_post_soften = mode >= 0 && mode <= 2 ? mode : 1;
}

static int post_soften_mode(void)
{
    int mode = g_post_soften;

    if (mode < 0) {
        const char *v = recomp_config_lookup("RECOMP_POST_SOFTEN", "post_soften");

        mode = (!v || !*v || strcmp(v, "sharp") == 0) ? 1 : strcmp(v, "off") == 0 ? 2 : 0;
        fprintf(stderr, "D3D8: post_soften = %s\n", mode == 1 ? "sharp" : mode == 2 ? "off"
                                                     : "console");
        g_post_soften = mode;
    }
    return mode;
}

/* 0: draw it as it is; 1: draw *out (a copy, its coordinates moved); 2: leave
 * it out. */
static int soften_pass(const void *verts, UINT stride, UINT count, void **out)
{
    const D3DVIEWPORT8 *vp = &g_device_state.viewport;
    IDirect3DBaseTexture8 *tex = d3d8_GetStageTexture(0);
    const D3D8VshInput *decl = NULL;
    const DWORD *code;
    DWORD handle = g_device_state.vertex_shader;
    int length, n = 0, i, uv = -1, mode = post_soften_mode();
    UINT w = 0, h = 0, v;
    float ox = 0.0f, oy = 0.0f, x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    float sx = rt_scale_x(), sy = rt_scale_y();

    if (!mode || !tex || IDirect3DBaseTexture8_GetType(tex) != D3DRTYPE_TEXTURE ||
        !((D3D8Texture *)tex)->screen_copy || !d3d8_base_size(tex, &w, &h) || !w || !h ||
        handle < 0x10000u || count < 3 || count > 64 || stride < 20)
        return 0;
    if (mode == 1 && sx <= 1.01f && sy <= 1.01f)
        return 0;
    if (!d3d8_vsh_get_slot((int)(handle - 0x10000u), NULL, &code, &length, &decl, &n) || !decl)
        return 0;
    for (i = 0; i < n; i++) {
        if (decl[i].format == RHI_FORMAT_R32G32_FLOAT) {
            if (uv >= 0)
                return 0;                        /* two coordinates: not this */
            uv = i;
        }
    }
    for (i = 0; i < n && !(decl[i].offset == 0 && (decl[i].format == RHI_FORMAT_R32G32B32_FLOAT ||
                                                   decl[i].format == RHI_FORMAT_R32G32B32A32_FLOAT)); i++)
        ;
    if (uv < 0 || i == n || decl[uv].offset + 8 > stride)
        return 0;
    for (v = 0; v < count; v++) {
        const float *p = (const float *)((const uint8_t *)verts + (size_t)v * stride);
        const float *t = (const float *)((const uint8_t *)verts + (size_t)v * stride + decl[uv].offset);
        float dx = p[0] - t[0] * (float)w, dy = p[1] - t[1] * (float)h;

        if (v == 0) {
            ox = dx;
            oy = dy;
        } else if (fabsf(dx - ox) > 0.05f || fabsf(dy - oy) > 0.05f) {
            return 0;                            /* not one shift: something else */
        }
        x0 = p[0] < x0 ? p[0] : x0; x1 = p[0] > x1 ? p[0] : x1;
        y0 = p[1] < y0 ? p[1] : y0; y1 = p[1] > y1 ? p[1] : y1;
    }
    if (fabsf(ox) > 2.5f || fabsf(oy) > 2.5f || (fabsf(ox) < 0.25f && fabsf(oy) < 0.25f))
        return 0;
    if (x0 > vp->X + 2.0f || y0 > vp->Y + 2.0f || x1 < vp->X + vp->Width - 3.0f ||
        y1 < vp->Y + vp->Height - 3.0f)
        return 0;                                /* not over the whole view */
    if (mode == 2)
        return 2;
    *out = malloc((size_t)count * stride);
    if (!*out)
        return 0;
    memcpy(*out, verts, (size_t)count * stride);
    for (v = 0; v < count; v++) {
        float *t = (float *)((uint8_t *)*out + (size_t)v * stride + decl[uv].offset);
        t[0] += ox * (1.0f - 1.0f / sx) / (float)w;
        t[1] += oy * (1.0f - 1.0f / sy) / (float)h;
    }
    return 1;
}

/*
 * reduce_flashes (RECOMP_REDUCE_FLASHES=1; OFF by default, for testing
 * only): an additive glow sprite that reaches behind the camera's near
 * plane is left out. Not ready: each vertex's depth is worked out from the
 * registers frame interpolation names, and many of a title's effect
 * programs transform through others, so smoke, light shafts and sights
 * near the camera were left out too (TS2's corridor sweep, 24 Nov 2026:
 * thousands of draws a minute, half of them read as behind the eye while
 * the game showed them in front). Telling such a glow apart needs the
 * depth the program itself puts out. A glow
 * spawned at the camera -- TimeSplitters 2's plasma bolt, on the frame it
 * leaves the gun -- is clipped to what is in front of the eye, and that is
 * the whole view: the screen washed white for a frame, again and again
 * while the trigger was held, which read as the screen blinking (24 Nov
 * 2026: draw 237 of the frame, one 64x32 glow sprite added at full
 * strength, took the picture's mean from 82 to 138). Only draws added onto
 * the picture (destination blend ONE) through a 3D program whose
 * declaration has a float position first; the depth of each vertex from
 * the title's model-view and projection registers (the ones it named for
 * frame interpolation).
 */
static int reduce_flashes(void)
{
    static int on = -1;

    if (on < 0) {
        const char *v = recomp_config_lookup("RECOMP_REDUCE_FLASHES", "reduce_flashes");
        on = v && (strcmp(v, "1") == 0 || strcmp(v, "on") == 0);
    }
    return on;
}

static int glow_through_camera(const void *verts, UINT stride, UINT count)
{
    const DWORD *rs = d3d8_GetRenderStates();
    const D3D8VshInput *decl = NULL;
    const DWORD *code;
    const float *m0, *m1, *m2, *pw;
    DWORD handle = g_device_state.vertex_shader;
    int length, n = 0, proj, first, groups, i;
    UINT v;

    if (!reduce_flashes() || !rs || !rs[D3DRS_ALPHABLENDENABLE] ||
        rs[D3DRS_DESTBLEND] != D3DBLEND_ONE || handle < 0x10000u || count < 3)
        return 0;
    d3d8_vsh_interp_registers(&proj, &first, &groups);
    if (proj < 0 || first < 0 || groups < 4)
        return 0;
    if (!d3d8_vsh_get_slot((int)(handle - 0x10000u), NULL, &code, &length, &decl, &n) || !decl)
        return 0;
    for (i = 0; i < n && !(decl[i].offset == 0 && (decl[i].format == RHI_FORMAT_R32G32B32_FLOAT ||
                                                   decl[i].format == RHI_FORMAT_R32G32B32A32_FLOAT)); i++)
        ;
    if (i == n || stride < 12)
        return 0;
    m0 = d3d8_vsh_constant(first);
    m1 = d3d8_vsh_constant(first + 1);
    m2 = d3d8_vsh_constant(first + 2);
    pw = d3d8_vsh_constant(proj + 3);            /* the row that makes w */
    if (!m0 || !m1 || !m2 || !pw || pw[2] == 0.0f)
        return 0;
    for (v = 0; v < count; v++) {
        const float *p = (const float *)((const uint8_t *)verts + (size_t)v * stride);
        float cx = m0[0] * p[0] + m0[1] * p[1] + m0[2] * p[2] + m0[3];
        float cy = m1[0] * p[0] + m1[1] * p[1] + m1[2] * p[2] + m1[3];
        float cz = m2[0] * p[0] + m2[1] * p[1] + m2[2] * p[2] + m2[3];
        float w = pw[0] * cx + pw[1] * cy + pw[2] * cz + pw[3];

        if (w < 0.05f)
            return 1;                            /* at or behind the eye */
    }
    return 0;
}

static HRESULT __stdcall dev_DrawPrimitiveUP(IDirect3DDevice8 *self, D3DPRIMITIVETYPE PrimitiveType, UINT PrimitiveCount, const void *pVertexData, UINT VertexStreamZeroStride)
{
    (void)self;
    g_d3d_draw_count++;
    uint32_t topology;
    UINT vertex_count, vb_size, ring_offset;
    const void *draw_data = pVertexData;
    void *converted = NULL, *softened = NULL;

    if (!pVertexData || !VertexStreamZeroStride) return E_INVALIDARG;
    {
        UINT n0 = 0;
        map_primitive_type(PrimitiveType, PrimitiveCount, &n0);
        if (PrimitiveType == D3DPT_QUADLIST)
            n0 = PrimitiveCount * 4;
        else if (PrimitiveType == D3DPT_TRIANGLEFAN)
            n0 = PrimitiveCount + 2;
        if (glow_through_camera(pVertexData, VertexStreamZeroStride, n0))
            return S_OK;
        switch (soften_pass(pVertexData, VertexStreamZeroStride, n0, &softened)) {
        case 2:
            return S_OK;
        case 1:
            pVertexData = softened;
            draw_data = softened;
            break;
        }
    }

    topology = map_primitive_type(PrimitiveType, PrimitiveCount, &vertex_count);
    if (vertex_count == 0) return E_INVALIDARG;

    /* Convert triangle fans and quad lists to triangle lists */
    if (PrimitiveType == D3DPT_TRIANGLEFAN || PrimitiveType == D3DPT_QUADLIST) {
        converted = convert_fan_or_quad(PrimitiveType, pVertexData,
                                         PrimitiveCount, VertexStreamZeroStride,
                                         &vertex_count);
        /* Without the converted copy, vertex_count is the triangle-list count
         * and would read past the caller's vertices. */
        if (!converted) {
            free(softened);
            return E_OUTOFMEMORY;
        }
        draw_data = converted;
    }

    vb_size = vertex_count * VertexStreamZeroStride;

    /* Upload to ring buffer */
    ring_offset = up_ring_upload(&g_up_vertex_ring, draw_data, vb_size);
    if (converted) free(converted);

    if (ring_offset == (UINT)-1) {
        free(softened);
        return E_OUTOFMEMORY;
    }

    /* Bind ring buffer at the right offset */
    rhi_set_vertex_buffer(0, g_up_vertex_ring.buffer, VertexStreamZeroStride, ring_offset);

    /* Vertex shader: try programmable VS first, fall back to FVF fixed-function */
    d3d8_shaders_prepare_draw(g_device_state.vertex_shader);  /* VS, then the combiner PS or the fixed-function one */

    /* Where a screen-space draw goes in widescreen: squeezed to 4:3 with
     * the HUD, or spanning the picture like a backdrop or a fade. After
     * prepare_draw, which is what decides whether this is a screen-space
     * draw at all. */
    d3d8_place_2d_draw(pVertexData, VertexStreamZeroStride, vertex_count);
    d3d8_states_apply();
    offset_points(topology);

    rhi_set_topology(topology);
    stage0_probe();
    {
        DWORD fb = feedback_begin();
        rhi_draw(vertex_count, 0);
        feedback_end(fb);
    }
    free(softened);

    /* Restore previous VB binding if any */
    if (g_cur_vb) {
        D3D8VertexBuffer *vb = (D3D8VertexBuffer *)g_cur_vb;
        rhi_set_vertex_buffer(0, vb->buffer, g_cur_vb_stride, 0);
    }
    return S_OK;
}

static HRESULT __stdcall dev_DrawIndexedPrimitiveUP(IDirect3DDevice8 *self, D3DPRIMITIVETYPE PrimitiveType, UINT MinVertexIndex, UINT NumVertices, UINT PrimitiveCount, const void *pIndexData, D3DFORMAT IndexDataFormat, const void *pVertexData, UINT VertexStreamZeroStride)
{
    (void)self; (void)MinVertexIndex;
    g_d3d_draw_count++;
    uint32_t topology;
    UINT index_count, vb_size, ib_size;
    UINT vb_offset, ib_offset;
    UINT idx_bytes;

    if (!pVertexData || !pIndexData || !VertexStreamZeroStride) return E_INVALIDARG;

    topology = map_primitive_type(PrimitiveType, PrimitiveCount, &index_count);
    if (index_count == 0) return E_INVALIDARG;


    idx_bytes = (IndexDataFormat == D3DFMT_INDEX32) ? 4 : 2;
    vb_size = NumVertices * VertexStreamZeroStride;
    ib_size = index_count * idx_bytes;

    /* Append vertices and indices to their rings; the draw reads them at
     * the returned offsets. */
    vb_offset = up_ring_upload(&g_up_vertex_ring, pVertexData, vb_size);
    if (vb_offset == (UINT)-1) return E_OUTOFMEMORY;
    ib_offset = up_ring_upload(&g_up_index_ring, pIndexData, ib_size);
    if (ib_offset == (UINT)-1) return E_OUTOFMEMORY;

    /* Bind, prepare, draw */
    rhi_set_vertex_buffer(0, g_up_vertex_ring.buffer, VertexStreamZeroStride, vb_offset);
    rhi_set_index_buffer(g_up_index_ring.buffer, idx_bytes * 8, ib_offset);

    /* Vertex shader: try programmable VS first, fall back to FVF fixed-function */
    d3d8_shaders_prepare_draw(g_device_state.vertex_shader);  /* VS, then the combiner PS or the fixed-function one */

    /* Where a screen-space draw goes in widescreen: squeezed to 4:3 with
     * the HUD, or spanning the picture like a backdrop or a fade. After
     * prepare_draw, which is what decides whether this is a screen-space
     * draw at all. */
    d3d8_place_2d_draw(pVertexData, VertexStreamZeroStride, NumVertices);
    d3d8_states_apply();
    offset_points(topology);

    rhi_set_topology(topology);
    stage0_probe();
    {
        DWORD fb = feedback_begin();
        rhi_draw_indexed(index_count, 0, 0);
        feedback_end(fb);
    }

    /* Restore previous bindings */
    if (g_cur_vb) {
        D3D8VertexBuffer *vb = (D3D8VertexBuffer *)g_cur_vb;
        rhi_set_vertex_buffer(0, vb->buffer, g_cur_vb_stride, 0);
    }
    if (g_cur_ib) {
        D3D8IndexBuffer *ib = (D3D8IndexBuffer *)g_cur_ib;
        rhi_set_index_buffer(ib->buffer, ib->format == D3DFMT_INDEX32 ? 32 : 16, 0);
    }
    return S_OK;
}

static HRESULT __stdcall dev_CreateTexture(IDirect3DDevice8 *self, UINT Width, UINT Height, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DTexture8 **ppTexture)
{
    (void)self; (void)Pool;
    return d3d8_CreateTextureImpl(Width, Height, Levels, Usage, Format, ppTexture);
}

static HRESULT __stdcall dev_CreateImageSurface(IDirect3DDevice8 *self, UINT Width, UINT Height, D3DFORMAT Format, IDirect3DSurface8 **ppSurface)
{
    (void)self;
    return d3d8_CreateImageSurfaceImpl(Width, Height, Format, ppSurface);
}

static HRESULT __stdcall dev_CreateCubeTexture(IDirect3DDevice8 *self, UINT EdgeLength, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DCubeTexture8 **ppCubeTexture)
{
    (void)self; (void)Pool;
    return d3d8_CreateCubeTextureImpl(EdgeLength, Levels, Usage, Format, ppCubeTexture);
}

static HRESULT __stdcall dev_CreateVolumeTexture(IDirect3DDevice8 *self, UINT Width, UINT Height, UINT Depth, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DVolumeTexture8 **ppVolumeTexture)
{
    (void)self; (void)Pool;
    return d3d8_CreateVolumeTextureImpl(Width, Height, Depth, Levels, Usage, Format, ppVolumeTexture);
}

static HRESULT __stdcall dev_CreateVertexBuffer(IDirect3DDevice8 *self, UINT Length, DWORD Usage, DWORD FVF, D3DPOOL Pool, IDirect3DVertexBuffer8 **ppVertexBuffer)
{
    (void)self; (void)Pool;
    return d3d8_CreateVertexBufferImpl(Length, Usage, FVF, ppVertexBuffer);
}

static HRESULT __stdcall dev_CreateIndexBuffer(IDirect3DDevice8 *self, UINT Length, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DIndexBuffer8 **ppIndexBuffer)
{
    (void)self; (void)Pool;
    return d3d8_CreateIndexBufferImpl(Length, Usage, Format, ppIndexBuffer);
}

static HRESULT __stdcall dev_CreateRenderTarget(IDirect3DDevice8 *self, UINT Width, UINT Height, D3DFORMAT Format, D3DMULTISAMPLE_TYPE MultiSample, BOOL Lockable, IDirect3DSurface8 **ppSurface)
{
    (void)self; (void)Lockable;
    RhiImageDesc td;
    RhiImage *img;
    UINT sample_count;

    if (!ppSurface || !Width || !Height) return E_INVALIDARG;

    sample_count = d3d8_msaa_sample_count(MultiSample);
    if (sample_count > 1) {
        RhiFormat fmt = d3d8_to_dxgi_format(Format);
        /* Validate against the host's limits; fall back gracefully. */
        if (!rhi_sample_count_supported(fmt, sample_count)) {
            UINT counts[] = { 9, 8, 4, 2, 1 };
            UINT i;
            for (i = 0; i < 5; i++) {
                if (counts[i] >= sample_count) continue;
                if (rhi_sample_count_supported(fmt, counts[i])) {
                    sample_count = counts[i];
                    break;
                }
            }
            if (sample_count > 1) {
                fprintf(stderr, "D3D8: MSAA %lu unsupported, falling back to %lu samples\n",
                        d3d8_msaa_sample_count(MultiSample) > 1 ? (unsigned long)d3d8_msaa_sample_count(MultiSample) : 0,
                        (unsigned long)sample_count);
            } else {
                sample_count = 1;
            }
        }
    }

    memset(&td, 0, sizeof(td));
    td.type = RHI_IMAGE_2D;
    {
        UINT s = d3d8_offscreen_scale(Width, Height);

        td.width = Width * s;
        td.height = Height * s;
    }
    td.depth = 1;
    td.mip_levels = 1;
    td.format = d3d8_to_dxgi_format(Format);
    td.samples = sample_count;
    td.sample_quality = 0;
    td.usage = RHI_USAGE_DEFAULT;
    td.bind = RHI_BIND_RENDER_TARGET | RHI_BIND_SAMPLED;

    img = rhi_image_create(&td, NULL);
    if (!img) {
        fprintf(stderr, "D3D8: CreateRenderTarget failed (fmt=0x%X %ux%u)\n", Format, Width, Height);
        return E_FAIL;
    }

    *ppSurface = d3d8_surface_create(img, 0, 0, Width, Height, Format,
                                     D3DPOOL_DEFAULT, D3DUSAGE_RENDERTARGET,
                                     MultiSample, NULL, 0);
    if (*ppSurface)
        ((D3D8Surface *)*ppSurface)->host_scale = td.width / Width;
    rhi_image_destroy(img);
    return *ppSurface ? S_OK : E_OUTOFMEMORY;
}

static HRESULT __stdcall dev_CreateDepthStencilSurface(IDirect3DDevice8 *self, UINT Width, UINT Height, D3DFORMAT Format, D3DMULTISAMPLE_TYPE MultiSample, IDirect3DSurface8 **ppSurface)
{
    (void)self;
    RhiImageDesc td;
    RhiImage *img;
    RhiFormat host;
    D3DFORMAT surface_format = Format;
    UINT sample_count;

    if (!ppSurface || !Width || !Height) return E_INVALIDARG;

    host = d3d8_to_dxgi_format(Format);
    if (host == RHI_FORMAT_R16_FLOAT) {
        /* F16 has no host depth equivalent; fall back to D16. */
        fprintf(stderr, "D3D8: F16 depth surface falling back to D16\n");
        host = RHI_FORMAT_D16_UNORM;
        surface_format = D3DFMT_D16;
    }

    sample_count = d3d8_msaa_sample_count(MultiSample);
    if (sample_count > 1) {
        if (!rhi_sample_count_supported(host, sample_count)) {
            UINT counts[] = { 9, 8, 4, 2, 1 };
            UINT i;
            for (i = 0; i < 5; i++) {
                if (counts[i] >= sample_count) continue;
                if (rhi_sample_count_supported(host, counts[i])) {
                    sample_count = counts[i];
                    break;
                }
            }
            if (sample_count > 1)
                fprintf(stderr, "D3D8: depth MSAA %lu unsupported, fallback %lu samples\n",
                        (unsigned long)d3d8_msaa_sample_count(MultiSample),
                        (unsigned long)sample_count);
            else
                sample_count = 1;
        }
    }

    /* At the scene's scale, as the colour targets it is drawn beside are
     * (d3d8_offscreen_scale); the device's own depth is the scene's already
     * and is not made here. */
    memset(&td, 0, sizeof(td));
    td.type = RHI_IMAGE_2D;
    {
        UINT s = d3d8_offscreen_scale(Width, Height);

        td.width = Width * s;
        td.height = Height * s;
    }
    td.depth = 1;
    td.mip_levels = 1;
    td.format = host;
    td.samples = sample_count;
    td.sample_quality = 0;
    td.usage = RHI_USAGE_DEFAULT;
    td.bind = RHI_BIND_DEPTH;

    img = rhi_image_create(&td, NULL);
    if (!img) {
        fprintf(stderr, "D3D8: CreateDepthStencilSurface failed (fmt=0x%X)\n", Format);
        return E_FAIL;
    }

    *ppSurface = d3d8_surface_create(img, 0, 0, Width, Height, surface_format,
                                     D3DPOOL_DEFAULT, D3DUSAGE_DEPTHSTENCIL,
                                     MultiSample, NULL, 0);
    if (*ppSurface)
        ((D3D8Surface *)*ppSurface)->host_scale = td.width / Width;
    rhi_image_destroy(img);
    return *ppSurface ? S_OK : E_OUTOFMEMORY;
}

/* D3D11 drops a shader resource view that aliases the render target being
 * bound, and never puts it back. That matters as soon as a title renders into
 * something it also samples -- an environment cube, rendered face by face
 * with the cube itself bound on a stage -- because the stage would read zero
 * for the rest of the frame. Every stage is re-applied around a target
 * switch: the one that aliases the new target is cleared deliberately, and
 * the others are restored.
 *
 * SetTexture is the only other place that binds these, so nothing else
 * reinstates them per draw. */
static void rebind_stage_srvs(RhiImage *target)
{
    DWORD stage;

    for (stage = 0; stage < MAX_TEXTURE_STAGES; stage++) {
        RhiView *srv = NULL;

        if (!g_cur_textures[stage])
            srv = empty_stage_view();
        else if (d3d8_base_resource(g_cur_textures[stage]) != target)
            srv = d3d8_base_srv(g_cur_textures[stage]);
        rhi_set_textures(stage, 1, &srv);
    }
}

static HRESULT __stdcall dev_SetRenderTarget(IDirect3DDevice8 *self, IDirect3DSurface8 *pRenderTarget, IDirect3DSurface8 *pZStencilSurface)
{
    (void)self;
    RhiView *rtv;
    RhiView *dsv = NULL;
    D3D8Surface *rt = (D3D8Surface *)pRenderTarget;
    D3D8Surface *ds = (D3D8Surface *)pZStencilSurface;

    /* Refused before anything changes, so a bad call leaves the old targets
     * bound on both sides. NULL is the back buffer (not D3D8, which refuses
     * it); a NULL depth surface is no depth, as in D3D8 -- the device's own
     * is the surface GetDepthStencilSurface returns at creation. */
    if (rt && !rt->rtv) {
        /* Said with the surface's shape the first few times and then
         * counted: Outrun 2 hits this once a frame for a cube face, and a
         * line a frame on the swapping thread is a cost of its own. */
        static unsigned refused;
        refused++;
        if (refused <= 3 || (refused % 1000) == 0)
            fprintf(stderr, "D3D8: SetRenderTarget on non-renderable surface: "
                    "%ux%u format %d usage 0x%X subresource %u (%u time(s))\n",
                    rt->width, rt->height, (int)rt->format, (unsigned)rt->usage,
                    rt->subresource, refused);
        return E_INVALIDARG;
    }
    if (ds && !ds->dsv) {
        fprintf(stderr, "D3D8: SetRenderTarget with non-depth stencil surface\n");
        return E_INVALIDARG;
    }
    /* D3D11 ignores a binding whose depth is not the target's size, which
     * would leave draws going to the previous target. */
    if (ds && (ds->width  != (rt ? rt->width  : g_device_state.width) ||
               ds->height != (rt ? rt->height : g_device_state.height))) {
        fprintf(stderr, "D3D8: SetRenderTarget with depth %ux%u for a %ux%u target\n",
                ds->width, ds->height,
                rt ? rt->width : g_device_state.width,
                rt ? rt->height : g_device_state.height);
        return E_INVALIDARG;
    }
    /* The same in host pixels: a target and a depth are made at the same
     * scale for the same size (d3d8_offscreen_scale), so this is a surface
     * made some other way, and the backend would ignore the pair. */
    if (ds && rt && (rt->host_scale > 1 ? rt->host_scale : 1) !=
                    (ds->host_scale > 1 ? ds->host_scale : 1)) {
        static int said;

        if (said++ < 4)
            fprintf(stderr, "D3D8: SetRenderTarget with a %ux%u depth at %ux for a target "
                    "at %ux; refused\n", ds->width, ds->height,
                    ds->host_scale > 1 ? ds->host_scale : 1,
                    rt->host_scale > 1 ? rt->host_scale : 1);
        return E_INVALIDARG;
    }
    if (rt) IDirect3DSurface8_AddRef(pRenderTarget);
    if (ds) IDirect3DSurface8_AddRef(pZStencilSurface);
    if (g_cur_rt) IDirect3DSurface8_Release(&g_cur_rt->iface);
    if (g_cur_ds) IDirect3DSurface8_Release(&g_cur_ds->iface);
    g_cur_rt = rt;
    g_cur_ds = ds;

    rtv = rt ? rt->rtv : g_device_state.rhi_default_rtv;
    dsv = ds ? ds->dsv : NULL;
    rhi_set_render_target(rtv, dsv);
    rebind_stage_srvs(rt ? rt->image : NULL);
    return S_OK;
}

static HRESULT __stdcall dev_GetRenderTarget(IDirect3DDevice8 *self, IDirect3DSurface8 **ppRenderTarget)
{
    (void)self;
    if (!ppRenderTarget) return E_INVALIDARG;
    if (g_cur_rt) {
        *ppRenderTarget = &g_cur_rt->iface;
        IDirect3DSurface8_AddRef(*ppRenderTarget);
    } else {
        *ppRenderTarget = NULL;
    }
    return S_OK;
}

static HRESULT __stdcall dev_GetDepthStencilSurface(IDirect3DDevice8 *self, IDirect3DSurface8 **ppZStencilSurface)
{
    (void)self;
    if (!ppZStencilSurface) return E_INVALIDARG;
    if (g_cur_ds) {
        *ppZStencilSurface = &g_cur_ds->iface;
        IDirect3DSurface8_AddRef(*ppZStencilSurface);
    } else {
        *ppZStencilSurface = NULL;
    }
    return S_OK;
}

/* The NV2A's screen-space offset, in guest pixels.
 *
 * The XDK adds 0.53125 to every screen position the hardware rasterises
 * (D3DDevice_SetScreenSpaceOffset stores the title's offset plus that
 * constant, 0x003C34D8 in Rainbow Six 3's 5659 build), which puts the
 * console's pixel centres on integer coordinates: the D3D8 rule titles write
 * their screen-space quads for, -0.5 to 639.5 over a 640-wide target. The
 * host puts them at +0.5, so everything was drawn half a pixel up and to the
 * left of where the console draws it. Alone that is a slight softening; in a
 * pass that reads the previous pass's pixels it accumulates. Rainbow Six 3's
 * bloom halves the picture eight times, and its glow came out 24 pixels above
 * the lights it belongs to, a ghost of the scene over every frame.
 *
 * Applied to the viewport, as the hardware applies it, so every draw moves:
 * pre-transformed, vertex programs and the fixed function alike. 0.5 rather
 * than 0.53125: the 1/32 is the hardware's rounding bias, and at 0.5 a
 * texel-for-pixel copy lands exactly. RECOMP_D3D8_PIXEL_OFFSET=<pixels>
 * overrides it (0 for the old placement).
 *
 * A title that draws everything through vertex programs may need none of
 * it (xbox_D3D8SetPixelOffset): the XDK folds the offset into the viewport
 * constants a program transforms with (c-38, 320.53125 for a 640-wide
 * viewport), so its output already carries it, and a program that writes
 * hardware coordinates itself -- a full-screen copy pass, 0 to 640 sampling
 * texels 0 to 640 -- is placed exactly with none. Moved half a pixel more,
 * Future Perfect's picture sat a whole console pixel right of xemu's (half
 * from the scene's draws, half again from its full-screen copy pass, which
 * resamples the moved scene), and at a raised resolution that pixel showed
 * as a black strip down the left edge, four screen pixels wide at 4x. */
static float g_title_pixel_offset = 0.5f;

void xbox_D3D8SetPixelOffset(float pixels)
{
    g_title_pixel_offset = pixels >= 0.0f && pixels <= 1.0f ? pixels : 0.5f;
}

static float pixel_offset(void)
{
    static int env = -1;
    static float env_offset;

    if (env < 0) {
        const char *e = getenv("RECOMP_D3D8_PIXEL_OFFSET");
        env = e && *e;
        env_offset = env ? (float)atof(e) : 0.5f;
        if (env_offset < 0.0f || env_offset > 1.0f)
            env_offset = 0.5f;
    }
    return env ? env_offset : g_title_pixel_offset;
}

static void apply_host_viewport(void)
{
    const D3DVIEWPORT8 *vp = &g_device_state.viewport;
    float sx = rt_scale_x(), sy = rt_scale_y();
    float k, cx;
    RhiViewport hv;

    if (!rhi_device_ready())
        return;

    hv.x         = ((FLOAT)vp->X + pixel_offset()) * sx;
    hv.y         = ((FLOAT)vp->Y + pixel_offset()) * sy;
    hv.width     = (FLOAT)vp->Width * sx;
    hv.height    = (FLOAT)vp->Height * sy;
    hv.min_depth = vp->MinZ;
    hv.max_depth = vp->MaxZ;
    if (g_point_depth_offset != 0.0f) {
        hv.min_depth += g_point_depth_offset;
        hv.max_depth += g_point_depth_offset;
        if (hv.min_depth < 0.0f) hv.min_depth = 0.0f;
        if (hv.max_depth > 1.0f) hv.max_depth = 1.0f;
    }

    /* In widescreen the whole scene is stretched horizontally at present,
     * which is right for geometry that went through a widened projection
     * and wrong for everything else. Squeezing the 2D viewport by the same
     * factor, about the middle of the scene, means the stretch puts it
     * back: a HUD laid out for 4:3 keeps its proportions and sits in the
     * centre. Nothing is resampled twice -- the squeeze is a viewport, so
     * the draw is simply rasterised narrower. The scissor follows it, in
     * d3d8_GetScissor. */
    if (two_d_squeeze(&k, &cx)) {
        hv.x = cx + (hv.x - cx) * k;
        hv.width *= k;
    }

    /* Hor+ for a title that can widen its field of view but not change its
     * aspect: its wider picture is taller by the same amount, so each 3D
     * viewport is drawn that much taller about the middle of the screen and
     * the rows that added fall off the top and bottom. Scaling the
     * rectangle rather than the projection keeps a title that draws through
     * several viewports in one frame (Max Payne, one for each portal)
     * joined up: every rectangle moves the way the picture inside it does.
     * A viewport may reach past its target; the rasteriser clips. */
    {
        float zoom, cy;

        if (three_d_vzoom(&zoom, &cy)) {
            hv.y = cy + (hv.y - cy) * zoom;
            hv.height *= zoom;
        }
    }

    rhi_set_viewports(1, &hv);
}

/* Called once per draw, from the shader path that knows which kind of
 * draw it is. Cheap when nothing changes, which is the common case: a
 * frame is a run of 3D draws and then a run of 2D ones. */
static void set_squeeze(BOOL on)
{
    if (!d3d8_display_wide_now())
        on = FALSE;
    if (g_2d_squeeze == (on ? TRUE : FALSE))
        return;
    g_2d_squeeze = on ? TRUE : FALSE;
    apply_host_viewport();
}

void d3d8_SetTwoDSqueeze(BOOL on)
{
    BOOL was = g_2d_screen_space;

    g_2d_screen_space = on ? TRUE : FALSE;
    /* The vertical zoom is for 3D draws only, so the viewport changes with
     * the kind of draw even where the squeeze does not. */
    if (was != g_2d_screen_space && g_3d_vzoom != 1.0f) {
        g_2d_squeeze = (on && d3d8_display_wide_now()) ? TRUE : FALSE;
        apply_host_viewport();
        return;
    }
    set_squeeze(on);
}

BOOL d3d8_GetTwoDSqueeze(void) { return g_2d_squeeze; }

/* The horizontal extent a screen-space draw can reach, in the title's own
 * screen pixels: its vertices, clipped by the scissor. FALSE when the
 * positions cannot be found.
 *
 * The vertices are the ones handed to the draw: everything reaches this
 * device as DrawPrimitiveUP, including the draws the title sourced from
 * a vertex buffer -- the HLE reads those itself and passes the bytes.
 * Position sits at the offset the program's own declaration gives for
 * the register it copies oPos from. */
/* Whether the last draw_extent measured a fixed-function draw. */
static BOOL g_extent_fixed_function;
/* Whether its vertices carry a position and nothing else: whatever the
 * stages hold, nothing varies across such a draw but where it is, so it is
 * flat colour. Gladius draws its fades and letterbox bars that way with the
 * last real texture still bound. */
static BOOL g_extent_position_only;

/* The title's own test for a screen-space draw (xbox_D3D8SetScreenSpaceTest),
 * and what it said of the draw in hand. */
static XboxD3D8ScreenSpaceTest g_title_2d_test;
static BOOL  g_title_2d_draw;
static float g_title_2d_lo, g_title_2d_hi;

void xbox_D3D8SetScreenSpaceTest(XboxD3D8ScreenSpaceTest test)
{
    g_title_2d_test = test;
}

static BOOL draw_extent(const void *vertices, UINT stride, UINT count,
                        float *lo_out, float *hi_out)
{
    const unsigned char *p = (const unsigned char *)vertices;
    UINT offset = 0, i;
    DWORD handle = g_device_state.vertex_shader;
    float lo = 3.4e38f, hi = -3.4e38f;
    float map_scale = 1.0f, map_offset = 0.0f;
    int mapped = 0;

    g_extent_fixed_function = FALSE;
    g_extent_position_only = FALSE;
    if (!p || !stride || !count)
        return FALSE;
    /* A draw the title's own test called screen-space: the extent is the
     * one that test worked out, since the vertices are not in pixels. */
    if (g_title_2d_draw) {
        lo = g_title_2d_lo;
        hi = g_title_2d_hi;
        g_extent_fixed_function = TRUE;
        if (g_scissor_enabled && !g_cur_rt) {
            if ((float)g_scissor.left > lo)  lo = (float)g_scissor.left;
            if ((float)g_scissor.right < hi) hi = (float)g_scissor.right;
        }
        *lo_out = lo;
        *hi_out = hi;
        return TRUE;
    }
    if (d3d8_vsh_is_programmable(handle)) {
        int reg = d3d8_vsh_bound_pos_input();

        if (reg < 0 || !d3d8_vsh_bound_input_offset(reg, &offset))
            return FALSE;
        mapped = d3d8_vsh_bound_pos_map(&map_scale, &map_offset);
        g_extent_position_only = offset == 0 && stride <= 3u * sizeof(float);
    } else if (d3d8_fvf_transformed(handle)) {
        /* Fixed function: the handle is the FVF, and a pre-transformed
         * vertex starts with its screen position. Asking the program
         * helpers instead answered for whichever program was bound last,
         * and usually not at all -- so a fixed-function backdrop never
         * escaped the squeeze: OutRun 2's menus came out as a 4:3 box with
         * the clear colour at the sides once its user-pointer 2D was
         * squeezed (49da008). */
        offset = 0;
        g_extent_fixed_function = TRUE;
    } else {
        return FALSE;
    }
    if (offset + sizeof(float) > stride)
        return FALSE;

    /* Every vertex, not a sample of them. A backdrop is not always a
     * quad -- this title builds several out of long strips -- and
     * measuring only the first few of those reported an extent that
     * stopped short of the edge, so the draw was squeezed and the seam
     * it was supposed to remove stayed. The bound is a sanity limit, not
     * a sample: screen-space draws are small, and this runs only for
     * them. */
    if (count > 8192)
        count = 8192;

    for (i = 0; i < count; i++) {
        float x;

        memcpy(&x, p + (size_t)i * stride + offset, sizeof x);
        if (x < lo) lo = x;
        if (x > hi) hi = x;
    }

    /* A program that maps its positions itself (oPos = v * c[a] + c[b]):
     * its pixels, then the guest's, through the same screen-space undo the
     * host program applies -- the mapping is in the render target's own
     * pixels, which for a multisampled screen are not the guest's. Without
     * this Gladius's -1..1 quads measured two pixels wide, so its fades and
     * letterbox bars never escaped the squeeze and covered only the middle
     * of a widescreen picture. */
    if (mapped) {
        float sc[4], so[4], a, b;
        int ss_on = 0;
        UINT gw = d3d8_GetGuestWidth();

        a = lo * map_scale + map_offset;
        b = hi * map_scale + map_offset;
        d3d8_vsh_get_screenspace(sc, so, &ss_on);
        if (ss_on && sc[0] != 0.0f && gw) {
            a = ((a - so[0]) / sc[0] + 1.0f) * 0.5f * (float)gw;
            b = ((b - so[0]) / sc[0] + 1.0f) * 0.5f * (float)gw;
        }
        lo = a < b ? a : b;
        hi = a < b ? b : a;
    }

    /* What the draw can reach, not what it is: a quad the size of the
     * screen under a scissor the size of a menu box is that box's
     * background. TimeSplitters 2 fills its difficulty list that way, and
     * measured unclipped it passed for a backdrop, stayed unsqueezed, and
     * showed as a dark panel beside the squeezed list. Both are in the
     * title's own screen pixels. */
    if (g_scissor_enabled && !g_cur_rt) {
        if ((float)g_scissor.left > lo)  lo = (float)g_scissor.left;
        if ((float)g_scissor.right < hi) hi = (float)g_scissor.right;
    }

    *lo_out = lo;
    *hi_out = hi;
    return TRUE;
}

/* Whether the bound textures make a draw a pass over the whole screen
 * rather than a picture placed on it: stage 0 is nothing or a few texels
 * (flat colour), or some stage holds a copy of the frame.
 *
 * Only stage 0 is asked about pictures. A title leaves textures bound on
 * stages its shader never reads, so a later stage holding something
 * large says nothing; TimeSplitters 2's glow passes, for one, have the
 * frame on stage 0 and a 1x1 white texture on stage 1. */
/* Whether stage 0 holds a frame the title rendered itself (scene_sized):
 * a picture of the screen, which spans it. Gladius crossfades between two
 * such snapshots at its scene changes, and squeezed, the outgoing scene
 * shrank into the middle of the incoming one. */
static BOOL draw_samples_scene(void)
{
    IDirect3DBaseTexture8 *tex = d3d8_GetStageTexture(0);
    UINT w = 0, h = 0;

    return tex && IDirect3DBaseTexture8_GetType(tex) == D3DRTYPE_TEXTURE &&
           (((D3D8Texture *)tex)->usage & D3DUSAGE_RENDERTARGET) &&
           d3d8_base_size(tex, &w, &h) && scene_sized(w, h);
}

static BOOL draw_is_screen_pass(void)
{
    IDirect3DBaseTexture8 *tex;
    UINT w = 0, h = 0;
    DWORD s;

    for (s = 0; s < 4; s++) {
        tex = d3d8_GetStageTexture(s);
        if (tex && IDirect3DBaseTexture8_GetType(tex) == D3DRTYPE_TEXTURE &&
            ((D3D8Texture *)tex)->screen_copy)
            return TRUE;
    }
    tex = d3d8_GetStageTexture(0);
    if (!tex)
        return TRUE;
    /* A frame the title rendered itself, the screen's size: a picture of the
     * screen, which spans it. Gladius crossfades between two such snapshots
     * at its scene changes, and squeezed, the outgoing scene shrank into
     * the middle of the incoming one. */
    if (draw_samples_scene())
        return TRUE;
    /* Up to 4x4: Gladius keeps a 4x4 white texture bound for its
     * untextured quads, its fades and cutscene letterbox bars among them,
     * and at 1x1 they stayed in the centred 4:3 box. */
    return d3d8_base_size(tex, &w, &h) && w <= 4 && h <= 4;
}

/* Does this draw cover the guest's full width, and so escape the 2D
 * squeeze?
 *
 * A screen-space draw that spans the screen is a backdrop, a fade, a
 * letterbox bar or a video frame, and squeezing it leaves the sides of a
 * widescreen picture showing whatever was behind. One that does not is a
 * HUD element, which belongs in the centred box. The difference is the
 * draw's own extent (draw_extent), so measure it rather than keep a list
 * of elements -- unless the title keeps the list (xbox_D3D8SetTwoDPlacement).
 *
 * When the extent is unavailable the answer is FALSE, which keeps the
 * squeeze. That is the safe way to be wrong: a squeezed backdrop is
 * visibly odd in one place, a stretched HUD is subtly wrong everywhere.
 */
BOOL d3d8_draw_escapes_squeeze(const void *vertices, UINT stride, UINT count)
{
    UINT guest_w = d3d8_GetGuestWidth();
    float lo, hi;

    if (!guest_w || !draw_extent(vertices, stride, count, &lo, &hi))
        return FALSE;

    /* How much of the width the draw covers, in the title's own screen
     * pixels. Coverage rather than "touches both edges": this title
     * builds its backdrop from overlapping strips, and the ones that run
     * off the left edge stop a little short of the right. Measured on a
     * menu the pieces fall into two groups with a gap between them:
     * backdrop from 77% of the width upwards, and everything smaller at
     * 70% and below. The threshold sits in that gap.
     *
     * It was 85% first, which split the backdrop rather than separating
     * it from the HUD: the widest strips passed and the rest did not, so
     * the tiling came apart and left an edge partway across where one
     * stopped and the squeezed next one began. A backdrop only looks
     * right if all of it is treated the same way.
     *
     * 75% is a measurement of one title's menu, not a principle, and the
     * gap it sits in is about six points wide. Another title may not
     * leave one.
     *
     * With centre_2d that measurement is not trusted at all. The same
     * title's menus still came apart at it: a glow drawn over the right
     * third of the screen was squeezed off the hex backdrop it was painted
     * to meet, leaving an edge, and a header that animates across the
     * threshold flickered between the two treatments. So there only a
     * whole-screen pass escapes: one covering the full width that is flat
     * colour -- a fade, a tint, a letterbox bar -- or that draws the frame
     * itself back over the frame, which squeezed would put a shrunken copy
     * of the picture in the middle of it. */
    if (d3d8_display_policy()->centre_2d)
        return ((hi - lo) >= (float)guest_w * 0.98f &&
                (draw_is_screen_pass() || g_extent_position_only))
               ? TRUE : FALSE;
    /* A fixed-function draw escapes only if it covers the whole width. The
     * 75% gap above was measured on program draws; OutRun 2 batches HUD
     * pieces into fixed-function draws, and one holding part of the score
     * spans more than 75% -- at that threshold it escaped and split the
     * score's digits across the screen. Its menu backdrop covers it all. */
    /* The title's rendered frame drawn back to the screen is the frame,
     * whoever draws it: Pro Evolution Soccer 5 composites its match with a
     * pre-transformed quad inset 9 pixels each side (97% of the width),
     * and squeezed, the whole match sat in a 4:3 box. */
    if ((hi - lo) >= (float)guest_w * 0.9f && draw_samples_scene())
        return TRUE;
    if (g_extent_fixed_function)
        return ((hi - lo) >= (float)guest_w * 0.98f) ? TRUE : FALSE;
    return ((hi - lo) >= (float)guest_w * 0.75f) ? TRUE : FALSE;
}

/* RECOMP_D3D8_2D_TAGS=1: every 120 frames, each placement tag the title
 * set, with its screen-space draws and the extent they reached (clipped by
 * the scissor, in the title's pixels). This is how a title project builds
 * its placement table: it tags draws with the code that made them, and
 * this says what each tag actually drew. */
typedef struct TwoDTagStat {
    uint32_t      tag;
    int           placement;
    unsigned long draws;
    float         lo, hi;       /* everything the tag drew in the window */
    float         widest;       /* its widest single draw */
} TwoDTagStat;

static TwoDTagStat   g_tag_stats[256];
static int           g_tag_count;
static int           g_tag_log = -1;
static unsigned long g_tag_frames;

static int two_d_tag_log(void)
{
    if (g_tag_log < 0) {
        const char *v = getenv("RECOMP_D3D8_2D_TAGS");
        g_tag_log = v && *v && strcmp(v, "0") != 0;
    }
    return g_tag_log;
}

static void two_d_tag_note(const void *vertices, UINT stride, UINT count)
{
    TwoDTagStat *t = NULL;
    float lo, hi;
    int i;

    for (i = 0; i < g_tag_count; i++)
        if (g_tag_stats[i].tag == g_2d_tag && g_tag_stats[i].placement == g_2d_placement) {
            t = &g_tag_stats[i];
            break;
        }
    if (!t) {
        if (g_tag_count == (int)(sizeof g_tag_stats / sizeof g_tag_stats[0]))
            return;
        t = &g_tag_stats[g_tag_count++];
        t->tag = g_2d_tag;
        t->placement = g_2d_placement;
        t->draws = 0;
        t->lo = 3.4e38f;
        t->hi = -3.4e38f;
        t->widest = 0.0f;
    }
    t->draws++;
    if (draw_extent(vertices, stride, count, &lo, &hi)) {
        if (lo < t->lo) t->lo = lo;
        if (hi > t->hi) t->hi = hi;
        if (hi - lo > t->widest) t->widest = hi - lo;
    }
}

static void two_d_tag_frame(void)
{
    static const char *names[] = { "auto", "stretch", "centre", "left", "right", "side", "edge" };
    UINT guest_w = d3d8_GetGuestWidth();
    int i;

    if (g_tag_log <= 0 || ++g_tag_frames % 120 != 0)
        return;
    fprintf(stderr, "[2D-TAGS] frame %lu: %d tag(s)\n", g_tag_frames, g_tag_count);
    for (i = 0; i < g_tag_count; i++) {
        const TwoDTagStat *t = &g_tag_stats[i];
        int pl = t->placement >= 0 && t->placement <= XBOX_D3D8_2D_EDGE ? t->placement : 0;

        fprintf(stderr, "[2D-TAGS]   tag %08X %-7s draws %6lu  x %7.1f..%7.1f (%5.1f%%) "
                "widest %5.1f%%\n", t->tag, names[pl], t->draws, t->lo, t->hi,
                t->hi >= t->lo && guest_w ? (t->hi - t->lo) * 100.0f / (float)guest_w : 0.0f,
                guest_w ? t->widest * 100.0f / (float)guest_w : 0.0f);
    }
    fflush(stderr);
    g_tag_count = 0;
}

void xbox_D3D8SetTwoDPlacement(int placement, uint32_t tag)
{
    int anchor;

    if (placement < XBOX_D3D8_2D_AUTO || placement > XBOX_D3D8_2D_EDGE)
        placement = XBOX_D3D8_2D_AUTO;
    g_2d_tag = tag;
    if (placement == g_2d_placement)
        return;
    g_2d_placement = placement;
    anchor = placement == XBOX_D3D8_2D_LEFT || placement == XBOX_D3D8_2D_RIGHT
             ? placement : XBOX_D3D8_2D_CENTRE;
    if (anchor == g_2d_anchor)
        return;
    g_2d_anchor = anchor;
    /* The anchor moved: a squeezed viewport already in place has to follow.
     * The scissor is recomputed at the next draw's state apply. */
    if (g_2d_squeeze)
        apply_host_viewport();
}

/* SIDE: the edge this draw is nearer, from where it sits in the title's
 * own pixels (clipped by the scissor). Thirds rather than halves, so that
 * a piece spanning the middle -- a message, a centred counter -- stays in
 * the middle. */
static int two_d_side_anchor(const void *vertices, UINT stride, UINT count)
{
    UINT guest_w = d3d8_GetGuestWidth();
    float lo, hi, mid;

    if (!guest_w || !draw_extent(vertices, stride, count, &lo, &hi))
        return XBOX_D3D8_2D_CENTRE;
    mid = (lo + hi) * 0.5f;
    if (mid < (float)guest_w / 3.0f)
        return XBOX_D3D8_2D_LEFT;
    if (mid > (float)guest_w * 2.0f / 3.0f)
        return XBOX_D3D8_2D_RIGHT;
    return XBOX_D3D8_2D_CENTRE;
}

int xbox_D3D8GetTwoDPlacement(uint32_t *tag)
{
    if (tag)
        *tag = g_2d_tag;
    return g_2d_placement;
}

/* Once per screen-space draw, after the shader path has said it is one:
 * where it goes in widescreen. The title's placement when it gave one,
 * otherwise the renderer's judgement from the draw's extent. */
void d3d8_place_2d_draw(const void *vertices, UINT stride, UINT count)
{
    /* A fixed-function draw through the title's projection is 3D to the
     * shader path. The title may know better: Max Payne draws its HUD, its
     * menus and its graphic novel as quads at one depth under the camera
     * that draws the world. */
    g_title_2d_draw = FALSE;
    if (!g_2d_screen_space && g_title_2d_test && vertices && stride && count &&
        !d3d8_vsh_is_programmable(g_device_state.vertex_shader)) {
        float lo = 0.0f, hi = 0.0f;

        if (g_title_2d_test(g_device_state.vertex_shader, vertices, stride, count,
                            (const float *)&g_device_state.transforms[D3DTS_WORLD],
                            (const float *)&g_device_state.transforms[D3DTS_VIEW],
                            (const float *)&g_device_state.transforms[D3DTS_PROJECTION],
                            &lo, &hi)) {
            g_title_2d_draw = TRUE;
            g_title_2d_lo = lo;
            g_title_2d_hi = hi;
            d3d8_SetTwoDSqueeze(TRUE);
        }
    }
    if (!g_2d_screen_space) {
        /* In perspective, onto the screen: xbox_D3D8SetWideFramesAuto. */
        if (!g_cur_rt)
            d3d8_display_note_3d_draw();
        return;
    }
    if (two_d_tag_log())
        two_d_tag_note(vertices, stride, count);
    if (!g_2d_squeeze)
        return;
    switch (g_2d_placement) {
    case XBOX_D3D8_2D_STRETCH:
        set_squeeze(FALSE);
        break;
    case XBOX_D3D8_2D_CENTRE:
    case XBOX_D3D8_2D_LEFT:
    case XBOX_D3D8_2D_RIGHT:
        break;
    case XBOX_D3D8_2D_SIDE: {
        int anchor = two_d_side_anchor(vertices, stride, count);

        if (anchor != g_2d_anchor) {
            g_2d_anchor = anchor;
            apply_host_viewport();
        }
        break;
    }
    case XBOX_D3D8_2D_EDGE: {
        /* Touching counts as reaching: a quad past the edge measures as
         * touching it under a scissor the size of the screen. */
        UINT guest_w = d3d8_GetGuestWidth();
        float lo, hi;

        if ((guest_w && draw_extent(vertices, stride, count, &lo, &hi) &&
             (lo <= 0.5f || hi >= (float)guest_w - 0.5f)) ||
            d3d8_draw_escapes_squeeze(vertices, stride, count))
            set_squeeze(FALSE);
        break;
    }
    default:
        if (d3d8_draw_escapes_squeeze(vertices, stride, count))
            set_squeeze(FALSE);
        break;
    }
}

static HRESULT __stdcall dev_SetViewport(IDirect3DDevice8 *self, const D3DVIEWPORT8 *pViewport)
{
    (void)self;
    if (pViewport) {
        g_device_state.viewport = *pViewport;
        apply_host_viewport();
    }
    return S_OK;
}

static HRESULT __stdcall dev_GetViewport(IDirect3DDevice8 *self, D3DVIEWPORT8 *pViewport)
{
    (void)self;
    if (pViewport) *pViewport = g_device_state.viewport;
    return S_OK;
}

static HRESULT __stdcall dev_SetMaterial(IDirect3DDevice8 *self, const D3DMATERIAL8 *pMaterial)
{
    (void)self;
    if (pMaterial) g_device_state.material = *pMaterial;
    return S_OK;
}

static HRESULT __stdcall dev_GetMaterial(IDirect3DDevice8 *self, D3DMATERIAL8 *pMaterial)
{
    (void)self;
    if (pMaterial) *pMaterial = g_device_state.material;
    return S_OK;
}

static HRESULT __stdcall dev_SetLight(IDirect3DDevice8 *self, DWORD Index, const D3DLIGHT8 *pLight)
{
    (void)self;
    if (Index < MAX_LIGHTS && pLight) g_device_state.lights[Index] = *pLight;
    return S_OK;
}

static HRESULT __stdcall dev_GetLight(IDirect3DDevice8 *self, DWORD Index, D3DLIGHT8 *pLight)
{
    (void)self;
    if (Index < MAX_LIGHTS && pLight) *pLight = g_device_state.lights[Index];
    return S_OK;
}

static HRESULT __stdcall dev_LightEnable(IDirect3DDevice8 *self, DWORD Index, BOOL Enable)
{
    (void)self;
    if (Index < MAX_LIGHTS) g_device_state.light_enable[Index] = Enable;
    return S_OK;
}

static HRESULT __stdcall dev_CreateVertexShader(IDirect3DDevice8 *self, const DWORD *pDeclaration, const DWORD *pFunction, DWORD *pHandle, DWORD Usage)
{
    (void)self; (void)pDeclaration; (void)Usage;
    if (!pHandle) return E_INVALIDARG;
    if (!pFunction) return E_INVALIDARG;
    /* Count instructions: each is 4 DWORDs, last has bit 0 of word[3] set (END flag) */
    {
        int i, num_insns = 0;
        for (i = 0; i < 136; i++) {
            num_insns++;
            if (pFunction[i * 4 + 3] & 1) break;  /* END bit in last word */
        }
        return d3d8_vsh_create_shader(pFunction, num_insns, pHandle);
    }
}

static HRESULT __stdcall dev_SetVertexShader(IDirect3DDevice8 *self, DWORD Handle)
{
    (void)self;
    g_device_state.vertex_shader = Handle;
    return S_OK;
}

static HRESULT __stdcall dev_GetVertexShader(IDirect3DDevice8 *self, DWORD *pHandle)
{
    (void)self;
    if (pHandle) *pHandle = g_device_state.vertex_shader;
    return S_OK;
}

static HRESULT __stdcall dev_SetVertexShaderConstant(IDirect3DDevice8 *self, INT Register, const void *pConstantData, DWORD ConstantCount)
{
    (void)self;
    d3d8_vsh_set_constant(Register, pConstantData, ConstantCount);
    return S_OK;
}

static HRESULT __stdcall dev_SetPixelShader(IDirect3DDevice8 *self, DWORD Handle)
{
    (void)self;
    g_device_state.pixel_shader = Handle;
    d3d8_combiners_set_pixel_shader(Handle);
    return S_OK;
}

static HRESULT __stdcall dev_GetPixelShader(IDirect3DDevice8 *self, DWORD *pHandle)
{
    (void)self;
    if (pHandle) *pHandle = g_device_state.pixel_shader;
    return S_OK;
}

static HRESULT __stdcall dev_SetPixelShaderConstant(IDirect3DDevice8 *self, INT Register, const void *pConstantData, DWORD ConstantCount)
{
    (void)self; (void)Register; (void)pConstantData; (void)ConstantCount;
    return S_OK;
}

static void __stdcall dev_SetGammaRamp(IDirect3DDevice8 *self, DWORD Flags, const D3DGAMMARAMP *pRamp)
{
    (void)self; (void)Flags; (void)pRamp;
}

static void __stdcall dev_GetGammaRamp(IDirect3DDevice8 *self, D3DGAMMARAMP *pRamp)
{
    (void)self; (void)pRamp;
}

static HRESULT __stdcall dev_SetPalette(IDirect3DDevice8 *self, DWORD PaletteNumber, const void *pEntries)
{
    (void)self;
    if (PaletteNumber >= D3D8_MAX_PALETTES) return E_INVALIDARG;
    d3d8_SetPalette(PaletteNumber, (const DWORD *)pEntries);

    /* A P8 texture bound to this stage bakes the palette at upload; re-bake
     * the raw indices so animated / colorized palettes take effect. */
    if (PaletteNumber < 4) {
        IDirect3DBaseTexture8 *tex = d3d8_GetStageTexture(PaletteNumber);
        if (tex) d3d8_refresh_palette(tex);
    }
    return S_OK;
}

static HRESULT __stdcall dev_BeginPush(IDirect3DDevice8 *self, DWORD Count, DWORD **ppPush)
{
    (void)self; (void)Count; (void)ppPush;
    /* TODO: Xbox push buffer emulation */
    return E_NOTIMPL;
}

static HRESULT __stdcall dev_EndPush(IDirect3DDevice8 *self, DWORD *pPush)
{
    (void)self; (void)pPush;
    return E_NOTIMPL;
}

/* DXGI sync interval for Swap. 1 waits for vertical blank, which is right
 * when this device is the title's display. A device run beside the title's
 * own D3D8 (hle_d3d8.c shadow mode) must not block: the title paces its
 * loader on frames presented, so a vsync wait here throttled Burnout 2 from
 * about 136 frames a second to 27 and cut how far a run got by two thirds. */
static UINT g_present_interval = 1;

void xbox_D3D8SetPresentInterval(UINT interval)
{
    g_present_interval = interval;
}

static HRESULT __stdcall dev_Swap(IDirect3DDevice8 *self, DWORD Flags)
{
    (void)self; (void)Flags;

    /* Pump Windows messages (same as dev_Present) */
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            ExitProcess(0);
        }
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    present_resolve();
    return (HRESULT)rhi_present(g_present_interval);
}

/* ================================================================
 * Frame interpolation's target (src/hle/hle_d3d8_interp.c)
 *
 * An in-between frame is drawn while the title's finished frame waits for
 * its vblank, so it cannot go to the scene target: that still holds the
 * frame about to be shown. Between Begin and End, "the back buffer" to
 * everything here -- SetRenderTarget(NULL), a screen copy, the resolve --
 * is a second image of the same size. The device depth buffer is shared:
 * the title's frame is finished with it, and the in-between frame starts
 * with the same clears that frame did.
 * ================================================================ */

static RhiImage *g_interp_image;
static RhiView  *g_interp_rtv, *g_interp_srv;
static UINT      g_interp_w, g_interp_h;
/* g_interp_on: declared above dump_presented, which names those frames. */

static void interp_target_destroy(void)
{
    rhi_view_destroy(g_interp_srv); g_interp_srv = NULL;
    rhi_view_destroy(g_interp_rtv); g_interp_rtv = NULL;
    rhi_image_destroy(g_interp_image); g_interp_image = NULL;
}

/* Trade the scene target for the other image, and rebind it if the back
 * buffer is what is bound. */
static void interp_target_swap(void)
{
    D3D8DeviceState *s = &g_device_state;
    RhiImage *image = s->rhi_scene_image;
    RhiView *rtv = s->rhi_default_rtv, *srv = s->rhi_scene_srv;

    s->rhi_scene_image = g_interp_image;
    s->rhi_default_rtv = g_interp_rtv;
    s->rhi_scene_srv = g_interp_srv;
    g_interp_image = image;
    g_interp_rtv = rtv;
    g_interp_srv = srv;
    if (!g_cur_rt)
        rhi_set_render_target(s->rhi_default_rtv, g_cur_ds ? g_cur_ds->dsv : NULL);
}

BOOL xbox_D3D8InterpBegin(void)
{
    D3D8DeviceState *s = &g_device_state;

    if (g_interp_on || !rhi_device_ready() || !s->rhi_scene_image)
        return FALSE;
    if (g_interp_image && (g_interp_w != s->width || g_interp_h != s->height))
        interp_target_destroy();
    if (!g_interp_image) {
        RhiImageDesc sd;

        memset(&sd, 0, sizeof sd);
        sd.type = RHI_IMAGE_2D;
        sd.width = s->width;
        sd.height = s->height;
        sd.depth = 1;
        sd.mip_levels = 1;
        sd.format = RHI_FORMAT_R8G8B8A8_UNORM;
        sd.samples = 1;
        sd.usage = RHI_USAGE_DEFAULT;
        sd.bind = RHI_BIND_RENDER_TARGET | RHI_BIND_SAMPLED;
        g_interp_image = rhi_image_create(&sd, NULL);
        if (g_interp_image)
            g_interp_rtv = rhi_view_create(g_interp_image, RHI_VIEW_RENDER_TARGET, NULL);
        if (g_interp_rtv)
            g_interp_srv = rhi_view_create(g_interp_image, RHI_VIEW_SAMPLED, NULL);
        if (!g_interp_srv) {
            interp_target_destroy();
            return FALSE;
        }
        g_interp_w = s->width;
        g_interp_h = s->height;
    }
    interp_target_swap();
    g_interp_on = TRUE;
    return TRUE;
}

/* The resolve and the present, without counting a frame: the title drew
 * none. */
void xbox_D3D8InterpPresent(void)
{
    if (!g_interp_on)
        return;
    follow_vrr();
    present_scene();
    rhi_present(g_present_interval);
}

void xbox_D3D8Represent(void)
{
    if (!rhi_device_ready())
        return;
    present_scene();
    rhi_present(g_present_interval);
}

void xbox_D3D8InterpEnd(void)
{
    if (!g_interp_on)
        return;
    interp_target_swap();
    g_interp_on = FALSE;
}

/* ================================================================
 * Vtable
 * ================================================================ */

static const IDirect3DDevice8Vtbl g_device_vtbl = {
    dev_QueryInterface,
    dev_AddRef,
    dev_Release,
    dev_GetDirect3D,
    dev_GetDeviceCaps,
    dev_GetDisplayMode,
    dev_GetCreationParameters,
    dev_Reset,
    dev_Present,
    dev_GetBackBuffer,
    dev_BeginScene,
    dev_EndScene,
    dev_Clear,
    dev_SetTransform,
    dev_GetTransform,
    dev_SetRenderState,
    dev_GetRenderState,
    dev_SetTextureStageState,
    dev_GetTextureStageState,
    dev_SetTexture,
    dev_GetTexture,
    dev_SetStreamSource,
    dev_GetStreamSource,
    dev_SetIndices,
    dev_GetIndices,
    dev_DrawPrimitive,
    dev_DrawIndexedPrimitive,
    dev_DrawPrimitiveUP,
    dev_DrawIndexedPrimitiveUP,
    dev_CreateTexture,
    dev_CreateVertexBuffer,
    dev_CreateIndexBuffer,
    dev_CreateRenderTarget,
    dev_CreateDepthStencilSurface,
    dev_SetRenderTarget,
    dev_GetRenderTarget,
    dev_GetDepthStencilSurface,
    dev_SetViewport,
    dev_GetViewport,
    dev_SetMaterial,
    dev_GetMaterial,
    dev_SetLight,
    dev_GetLight,
    dev_LightEnable,
    dev_SetVertexShader,
    dev_GetVertexShader,
    dev_SetVertexShaderConstant,
    dev_SetPixelShader,
    dev_GetPixelShader,
    dev_SetPixelShaderConstant,
    dev_SetGammaRamp,
    dev_GetGammaRamp,
    dev_SetPalette,
    dev_BeginPush,
    dev_EndPush,
    dev_Swap,
    /* Extensions appended by xboxrecomp (slots after the historical ones) */
    dev_CreateImageSurface,
    dev_CreateCubeTexture,
    dev_CreateVolumeTexture,
};

/* ================================================================
 * Public API
 * ================================================================ */

IDirect3DDevice8 *xbox_GetD3DDevice(void)
{
    return g_device_initialized ? &g_device : NULL;
}

/* ================================================================
 * IDirect3D8 factory implementation
 * ================================================================ */

static IDirect3D8 g_d3d8;
static LONG g_d3d8_ref = 0;

static HRESULT __stdcall d3d8_QueryInterface(IDirect3D8 *self, const IID *riid, void **ppv)
{
    (void)self; (void)riid; (void)ppv;
    return E_NOINTERFACE;
}

static ULONG __stdcall d3d8_AddRef(IDirect3D8 *self)
{
    (void)self;
    return (ULONG)InterlockedIncrement(&g_d3d8_ref);
}

static ULONG __stdcall d3d8_Release(IDirect3D8 *self)
{
    (void)self;
    return (ULONG)InterlockedDecrement(&g_d3d8_ref);
}

static HRESULT __stdcall d3d8_CreateDevice(IDirect3D8 *self, UINT Adapter, DWORD DeviceType, HWND hFocusWindow, DWORD BehaviorFlags, D3DPRESENT_PARAMETERS *pPP, IDirect3DDevice8 **ppDevice)
{
    (void)self; (void)Adapter; (void)DeviceType; (void)BehaviorFlags;
    HRESULT hr;

    if (!pPP || !ppDevice) return E_INVALIDARG;

    memset(&g_device_state, 0, sizeof(g_device_state));
    g_device_state.ref_count = 1;

    if (!pPP->hDeviceWindow) pPP->hDeviceWindow = hFocusWindow;

    hr = create_device_and_swap_chain(&g_device_state, pPP);
    if (FAILED(hr)) return hr;

    hr = create_render_targets(&g_device_state);
    if (FAILED(hr)) return hr;

    /* The device's own depth buffer, bound as the current depth surface.
     * Anything a previous device left behind goes first. */
    if (g_cur_rt) { IDirect3DSurface8_Release(&g_cur_rt->iface); g_cur_rt = NULL; }
    if (g_cur_ds) { IDirect3DSurface8_Release(&g_cur_ds->iface); g_cur_ds = NULL; }
    if (g_auto_ds) { IDirect3DSurface8_Release(&g_auto_ds->iface); g_auto_ds = NULL; }
    g_auto_ds = (D3D8Surface *)d3d8_surface_create(g_device_state.depth_image, 0, 0,
                                                   g_device_state.width,
                                                   g_device_state.height,
                                                   D3DFMT_D24S8, D3DPOOL_DEFAULT,
                                                   D3DUSAGE_DEPTHSTENCIL,
                                                   D3DMULTISAMPLE_NONE, NULL, 0);
    if (!g_auto_ds || !g_auto_ds->dsv) {
        fprintf(stderr, "D3D8: device depth surface could not be wrapped\n");
        if (g_auto_ds) { IDirect3DSurface8_Release(&g_auto_ds->iface); g_auto_ds = NULL; }
        return E_FAIL;
    }
    g_cur_ds = g_auto_ds;
    IDirect3DSurface8_AddRef(&g_auto_ds->iface);
    rhi_set_render_target(g_device_state.rhi_default_rtv, g_auto_ds->dsv);

    d3d8_init_default_states(&g_device_state);

    /* Set the initial viewport (no backend guesses one) */
    {
        RhiViewport vp;
        vp.x = 0.0f;
        vp.y = 0.0f;
        vp.width = (float)g_device_state.width;
        vp.height = (float)g_device_state.height;
        vp.min_depth = 0.0f;
        vp.max_depth = 1.0f;
        rhi_set_viewports(1, &vp);
    }

    /* Initialize shader and state subsystems */
    hr = d3d8_shaders_init();
    if (FAILED(hr)) {
        fprintf(stderr, "D3D8: Shader init failed: 0x%08lX\n", (unsigned long)(uint32_t)hr);
        return hr;
    }

    hr = d3d8_states_init();
    if (FAILED(hr)) {
        fprintf(stderr, "D3D8: State init failed: 0x%08lX\n", (unsigned long)(uint32_t)hr);
        return hr;
    }

    hr = d3d8_combiners_init();
    if (FAILED(hr)) {
        fprintf(stderr, "D3D8: Combiner init failed: 0x%08lX\n", (unsigned long)(uint32_t)hr);
        /* Non-fatal: fall back to fixed-function pixel shaders */
    }

    hr = d3d8_vsh_init();
    if (FAILED(hr)) {
        fprintf(stderr, "D3D8: VSH init failed: 0x%08lX\n", (unsigned long)(uint32_t)hr);
        /* Non-fatal: fall back to FVF vertex shaders */
    }

    g_device.lpVtbl = &g_device_vtbl;
    g_device_initialized = TRUE;

    *ppDevice = &g_device;
    fprintf(stderr, "D3D8: Device created (%ux%u)\n", g_device_state.width, g_device_state.height);
    return S_OK;
}

static const IDirect3D8Vtbl g_d3d8_vtbl = {
    d3d8_QueryInterface,
    d3d8_AddRef,
    d3d8_Release,
    d3d8_CreateDevice,
};

IDirect3D8 *xbox_Direct3DCreate8(UINT SDKVersion)
{
    (void)SDKVersion;
    g_d3d8.lpVtbl = &g_d3d8_vtbl;
    g_d3d8_ref = 1;
    return &g_d3d8;
}
