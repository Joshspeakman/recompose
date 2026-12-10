/*
 * launcher.c -- the window a player opens before the game.
 *
 * Its whole job: show the handful of settings that are worth choosing,
 * write them to the file the runtime reads, start the game and get out
 * of the way. Everything else the runtime can be told stays where it
 * was, in environment variables, for people who want it.
 *
 * It can be driven entirely with a pad. That is not a flourish: the
 * front ends this ships inside -- a living-room build, GameNative and
 * the like -- may never see a keyboard, and a launcher that needs a
 * mouse to get past is a launcher that stops the game starting. D-pad
 * or stick to move, A to play, B to quit, shoulders to change tab.
 *
 * The drawing is all in launcher_theme.c, so this file is about what the
 * settings are and how they are moved between, not about pixels. The window
 * is the front end's (launcher.h), so nothing here is one host's.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>        /* game_intact: a release's junctions */
#define strcasecmp _stricmp
#else
#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>
#endif
#if defined(__APPLE__)
#include <ftw.h>
#include <sys/xattr.h>
#endif

#include "launcher.h"
#include "launcher_theme.h"
#include "launcher_art.h"
#include "launcher_bindings.h"
#ifdef LAUNCHER_GAMES
#include "launcher_games.h"
#endif
#include "recomp_config.h"
#include "recomp_pad.h"
#include "net_upnp.h"
#include "net_session.h"
#include "platform/host_main.h"

#ifndef LAUNCHER_GAME_EXE
#define LAUNCHER_GAME_EXE "game.exe"
#endif
/* The image the game boots, which the launcher reads for its name and id.
 * recomp_add_launcher reads it out of the title's main.c, as it does the
 * folder. */
#ifndef LAUNCHER_GAME_XBE
#define LAUNCHER_GAME_XBE "default.xbe"
#endif

#define LAUNCHER_PATH 1024

/* Who asks about the firewall, and the clipboard's keys, as the player
 * knows them. */
#if defined(__APPLE__)
#define LAUNCHER_FIREWALL  "macOS"
#define LAUNCHER_COPY_KEY  "Cmd+C"
#define LAUNCHER_PASTE_KEY "Cmd+V"
#elif defined(_WIN32)
#define LAUNCHER_FIREWALL  "Windows"
#define LAUNCHER_COPY_KEY  "Ctrl+C"
#define LAUNCHER_PASTE_KEY "Ctrl+V"
#else
#define LAUNCHER_FIREWALL  "Your system"
#define LAUNCHER_COPY_KEY  "Ctrl+C"
#define LAUNCHER_PASTE_KEY "Ctrl+V"
#endif

/* The client area as it really is. On a display at 125% these are not
 * LAUNCHER_WINDOW_W/H: asking Windows not to scale us and then laying out
 * against the true size is the difference between a crisp launcher and
 * one stretched up from a smaller drawing. */
static int g_cw = LAUNCHER_WINDOW_W, g_ch = LAUNCHER_WINDOW_H;
/* Where the rows of a tab go: the plain launcher's numbers, which the
 * showcase layout moves into its panels (launcher_showcase.inc). */
static int g_row_x = 60, g_row_y = 168, g_row_w = LAUNCHER_WINDOW_W - 120;
static int g_row_pitch = 62, g_row_h = 52;
static int g_row_gap, g_row_gap_at;     /* extra space over row g_row_gap_at and on (showcase) */
static int g_content_bottom = LAUNCHER_WINDOW_H - 96;
#ifdef LAUNCHER_SHOWCASE
static int sc_nav(int dx, int dy, int accept, int cancel, int tabdelta);   /* launcher_showcase.inc */
#endif
#ifdef LAUNCHER_HERO
static void hx_tick(void);                /* launcher_hero.inc */
static void hx_key(int key);
static int  hx_char(unsigned ch);
#endif
#ifdef LAUNCHER_GAMES
static void game_pick(int i);             /* below: everything becomes that game's */
#endif

/* ------------------------------------------------------------- settings */

/* ROW_ACTION: pressed (Enter, A or a click), not stepped or typed into:
 * Find a Game, Password. */
typedef enum { ROW_INT, ROW_BOOL, ROW_CHOICE, ROW_TEXT, ROW_ACTION } RowKind;

typedef struct Row {
    const char *label;
    const char *help;
    RowKind     kind;
    int         lo, hi;                 /* ROW_INT */
    const char *const *choices;         /* ROW_CHOICE, NULL terminated */
    int        *ival;                   /* ROW_INT / ROW_BOOL / ROW_CHOICE index */
    char       *text;                   /* ROW_TEXT: typed into, Ctrl+V pastes */
    size_t      text_len;
    const char *empty;                  /* ROW_TEXT, ROW_ACTION: shown while there is no value */
    int         digits;                 /* ROW_TEXT: only 0-9 may be typed */
    int         action;                 /* ROW_ACTION: which one (ACT_*) */
} Row;

enum { ACT_NONE, ACT_FIND_GAME, ACT_PASSWORD, ACT_START_GAME };

static const char *const k_frame_caps_console[] = { "adaptive", "60", "30", "0", NULL };
/* A title whose logic keeps time (recomp_title_keeps_time) runs at the
 * right speed above 60 too, so it is offered the common display rates.
 * Adaptive 60 stays first, and the default. */
static const char *const k_frame_caps_time[] = {
    "adaptive", "60", "30", "90", "120", "144", "165", "240", "0", NULL
};
static const char *const *k_frame_caps = k_frame_caps_console;

static RecompSettings g_settings;
static int            g_frame_cap_index;   /* into k_frame_caps */
static int            g_widescreen;        /* the row; settings_save applies it */
/* post_soften: the file's words and what the row shows */
static const char *const k_soften_values[] = { "sharp", "console", "off", NULL };
static const char *const k_soften_labels[] = { "Sharp", "As the console", "Off", NULL };
static int            g_soften_index;

#if defined(LAUNCHER_GAMES) && defined(_WIN32)
/* The renderer, in the Graphics panel's Advanced part (a launcher of several
 * games has its cards for the games): the title's own first, marked the
 * default, and written "auto" when it is the one chosen. */
#define LAUNCHER_RENDERER_ROW 1
static const char *const k_renderer_vk_values[] = { "vulkan", "d3d11", NULL };
static const char *const k_renderer_vk_labels[] = { "Vulkan (default)", "Direct3D 11", NULL };
static const char *const k_renderer_dx_values[] = { "d3d11", "vulkan", NULL };
static const char *const k_renderer_dx_labels[] = { "Direct3D 11 (default)", "Vulkan", NULL };
static int            g_renderer_index;
static int renderer_vulkan_first(void)
{
    const char *t = recomp_title_setting_default("renderer");
    return t && !strcmp(t, "vulkan");
}
#endif
#ifdef LAUNCHER_GAMES
static Row  g_adv_rows[2];                 /* the Advanced panel's; none without one */
#endif
static int  g_adv_count;

static Row  g_video_rows[14];
static int  g_video_count;

/* ---- System Link ---- */

/* The rows depend on the mode: a host is not asked for an address, and a
 * joining copy is not asked about its router. */
/* A title whose build supports online co-op (recomp_add_launcher ... COOP)
 * gets two more: the whole game on both machines, only the controllers
 * between them (src/kernel/recomp_lockstep_net.c). They share the address
 * row, and the router row, with System Link; they save coop = host|join. */
#ifdef LAUNCHER_COOP
static const char *const k_link_modes[] = { "off", "host", "join", "coop-host", "coop-join", NULL };
#else
static const char *const k_link_modes[] = { "off", "host", "join", NULL };
#endif
#define LINK_OFF   0
#define LINK_HOST  1
#define LINK_JOIN  2
#define LINK_COOP_HOST 3
#define LINK_COOP_JOIN 4
#define LINK_BY_HAND (-1)               /* "udp", set in the file; kept as it is */
#define LINK_HOSTS(m) ((m) == LINK_HOST || (m) == LINK_COOP_HOST)
#define LINK_JOINS(m) ((m) == LINK_JOIN || (m) == LINK_COOP_JOIN)
#define LINK_COOP(m)  ((m) == LINK_COOP_HOST || (m) == LINK_COOP_JOIN)

static int           g_link_mode;
static char          g_port_text[8];
static Row           g_link_rows[10];
/* A host's listing on the server's session list (online_listing; net_session.h):
 * Private (the code is the key) or Public (Find a Game shows it, by the name
 * and password below). */
static const char *const k_listing[] = { "Private", "Public", NULL };
static int           g_link_listing;
#ifndef LAUNCHER_SESSION_NAME
#define LAUNCHER_SESSION_NAME "Timeslip game"   /* the server's name for an unnamed one */
#endif
/* The session list's dialogs, over everything (below, "Find a Game"). */
static int  dlg_open(void);
static void dlg_nav(int dx, int dy, int accept, int cancel);
static void dlg_char(unsigned ch);
static void dlg_click(int mx, int my);
static void dlg_hover(int mx, int my);
static void dlg_tick(void);
static void dlg_draw(void);
static void link_action(int action);
static int  play_announces(void);
/* Directly, or through an online server (online_via, online_server): the
 * row that chooses, and whether the rows are a server's. */
static const char *const k_link_via[] = { "direct", "server", NULL };
static int           g_link_via;
#define LINK_VIA_SERVER (g_link_via == 1 && g_link_mode != LINK_OFF && g_link_mode != LINK_BY_HAND)
static int           g_link_count;
static char          g_lan_addr[64];    /* this PC on its network */
static NetUpnpResult g_probe;           /* what the router said */
static volatile long g_probe_state;     /* 0 not asked, 1 asking, 2 answered */
static uint64_t      g_copied_until;    /* "copied" shown until then */

/* ---- input ---- */

static BindConfig g_bind;
static int        g_bind_port;          /* 0..3, the controller being edited */
static int        g_bind_top;           /* first control shown: the list scrolls */
static int        g_bind_col;           /* 0 pad, 1 keyboard and mouse */
static int        g_capturing;          /* waiting for a press to bind */
static int        g_capture_armed;      /* everything released since we started */
static int        g_bind_dirty;

/* Which row of whichever list is showing. Declared here rather than with
 * the rest of the window state because the capture below reads it. */
static int        g_sel;

#define BIND_ROWS_VISIBLE 8           /* the head rows and the first two controls */

/* The input list starts with rows that are not controls: which controller
 * is being edited, what it reads from, mouse look, and putting it back.
 * They live in the list rather than off to one side so they are reached
 * the same way as everything else -- one way to move, one way to
 * change, and no second idea to learn. */
#define BIND_HEAD_ROWS 6
#define BIND_ROW_PORT   0
#define BIND_ROW_DEVICE 1
#define BIND_ROW_API    2       /* SDL3 or XInput, for every controller */
#define BIND_ROW_MOUSE  3       /* mouse look: this game's setting, not the bindings' */
#define BIND_ROW_SENS   4       /* how far the mouse pushes the stick */
#define BIND_ROW_RESET  5
#define BIND_TOTAL_ROWS (BIND_HEAD_ROWS + BIND_CONTROLS)

static const char *frame_cap_label(int i)
{
    static char label[32];
    const char *cap = k_frame_caps[i];

    if (strcmp(cap, "adaptive") == 0)
        return "Adaptive (as the console)";
    if (strcmp(cap, "0") == 0)
        return "Uncapped";
    snprintf(label, sizeof label, "%s frames a second", cap);
    return label;
}

static void build_rows(void)
{
    Row *r = g_video_rows;

    r->label = "Resolution";
    r->help  = "Render larger than the console, then filter back down. Costs little.";
    r->kind  = ROW_INT; r->lo = 1; r->hi = 8; r->ival = &g_settings.resolution_scale;
    r++;

#ifndef LAUNCHER_NO_WIDESCREEN
    /* Hidden for a title built with recomp_add_launcher(... NO_WIDESCREEN),
     * where a wider picture cannot be right; settings_save writes it off.
     *
     * One switch. There were two -- this and "Wide camera", the Hor+ factor
     * -- and which pair was right depended on whether the game has a 16:9
     * mode of its own, which a player has no way to know: the wrong pair
     * was a stretched picture, or a view widened twice. The game works that
     * out for itself now, when it starts (recomp_config.h, "widescreen"),
     * and all that is left to say here is what this game will do with the
     * switch, as its project describes it. */
    r->label = "Widescreen";
    switch (recomp_widescreen_title_mode()) {
    case RECOMP_WIDE_NATIVE:
        r->help = "Play at 16:9, in the game's own widescreen mode.";
        break;
    case RECOMP_WIDE_HOR_PLUS:
        r->help = "Play at 16:9. The camera is widened to match, so you see more"
                  " to the sides.";
        break;
    default:
        r->help = "Play at 16:9, in the game's own widescreen mode. A game without"
                  " one will look stretched.";
        break;
    }
    r->kind  = ROW_BOOL; r->ival = &g_widescreen;
    r++;
#endif

    r->label = "Texture sharpness";
    r->help  = "Sharpen textures seen at a glancing angle: floors, walls, roads.";
    r->kind  = ROW_INT; r->lo = 1; r->hi = 16; r->ival = &g_settings.anisotropy;
    r++;

    r->label = "Post-processing";
    r->help  = "The game's soften pass. Sharp keeps it one screen pixel wide; as"
               " the console, it smears at a higher resolution.";
    r->kind  = ROW_CHOICE; r->choices = k_soften_labels; r->ival = &g_soften_index;
    r++;

    r->label = "Frame rate";
    r->help  = recomp_title_keeps_time()
             ? "Adaptive paces the game at 60, as the console did. This game keeps"
               " time, so it plays right faster too. F10 changes it while playing."
             : "Adaptive paces the game the way the console did. F10 changes it"
               " while playing.";
    r->kind  = ROW_CHOICE; r->choices = k_frame_caps; r->ival = &g_frame_cap_index;
    r++;

    r->label = "Show frame rate";
    r->help  = "Start with the counter on screen. F9 toggles it while playing.";
    r->kind  = ROW_BOOL; r->ival = &g_settings.fps_overlay;
    r++;

    r->label = "Fullscreen";
    r->help  = "Fill the screen, without a window frame. Alt+Enter switches in game.";
    r->kind  = ROW_BOOL; r->ival = &g_settings.fullscreen;
    r++;

    r->label = "Variable refresh rate";
    r->help  = "In fullscreen on a G-SYNC or FreeSync display: an even 60, no judder.";
    r->kind  = ROW_BOOL; r->ival = &g_settings.vrr;
    r++;

    r->label = "Frame interpolation";
    r->help  = "Draw frames between the game's own: smoother motion while the game"
               " still runs at 60. Best with Variable refresh rate.";
    r->kind  = ROW_INT; r->lo = 1; r->hi = 4; r->ival = &g_settings.frame_interp;
    r++;

    g_video_count = (int)(r - g_video_rows);

    g_adv_count = 0;
#ifdef LAUNCHER_RENDERER_ROW
    r = g_adv_rows;
    r->label = "Renderer";
    r->help  = renderer_vulkan_first()
             ? "Vulkan draws the game, as on Linux. Direct3D 11 is Windows' own,"
               " for a machine where Vulkan gives trouble. From the next start."
             : "Direct3D 11 is Windows' own. Vulkan is the renderer Linux uses."
               " From the next start.";
    r->kind  = ROW_CHOICE;
    r->choices = renderer_vulkan_first() ? k_renderer_vk_labels : k_renderer_dx_labels;
    r->ival = &g_renderer_index;
    r++;
    g_adv_count = (int)(r - g_adv_rows);
#endif
}

static const char *link_via_label(int i)
{
    return i == 1 ? "Through an online server" : "Directly";
}

static const char *link_mode_label(int i)
{
    switch (i) {
    case LINK_HOST: return "Host a session";
    case LINK_JOIN: return "Join a session";
    case LINK_COOP_HOST: return "Host online co-op";
    case LINK_COOP_JOIN: return "Join online co-op";
    case LINK_BY_HAND: return "udp (set in the settings file)";
    default: return "Off";
    }
}

/* The last row whenever System Link is on: PLAY is always a game alone, and
 * this starts the one played together, as the rows above set it. */
static Row *add_start_row(Row *r)
{
    if (g_link_mode == LINK_OFF)
        return r;                          /* nothing to start together */
    r->label  = "Start Game";
    r->help   = "Starts the game in this Play Together session: hosting it or joining it, as set above.";
    r->kind   = ROW_ACTION; r->action = ACT_START_GAME; r->empty = "press to start";
    return r + 1;
}

static void build_link_rows(void)
{
    Row *r = g_link_rows;

    memset(g_link_rows, 0, sizeof g_link_rows);

    r->label = "System Link";
    r->help  = "Play with other copies over a network. Host: this PC is the session"
               " your friends join. Join: play in a friend's session.";
    r->kind  = ROW_CHOICE; r->choices = k_link_modes; r->ival = &g_link_mode;
    r++;

    if (g_link_mode != LINK_OFF && g_link_mode != LINK_BY_HAND) {
        r->label = "Connect";
        r->help  = "Directly: the host's router lets friends in (UPnP, or a port"
                   " forwarded by hand). Through an online server: everyone connects"
                   " to one server, nobody opens a port. SET UP A SERVER, above the"
                   " rows, shows how to run one.";
        r->kind  = ROW_CHOICE; r->choices = k_link_via; r->ival = &g_link_via;
        r++;
    }
    if (LINK_VIA_SERVER) {
        r->label = "Server address";
        r->help  = "The online server everyone uses, like name.fly.dev, with :port if"
                   " not 27630. Type it, or " LAUNCHER_PASTE_KEY " to paste.";
        r->kind  = ROW_TEXT; r->text = g_settings.online_server;
        r->text_len = sizeof g_settings.online_server; r->empty = "type the server's address";
        r++;
        if (LINK_JOINS(g_link_mode)) {
            r->label  = "Find a Game";
            r->help   = "Public sessions on this server: pick one, and its session code is filled in.";
            r->kind   = ROW_ACTION; r->action = ACT_FIND_GAME; r->empty = "press to look";
            r++;
        }
        r->label = "Session code";
        r->help  = "Everyone in the game types the same code: it is how the server puts"
                   " you together, and keeps others out. At least four characters.";
        r->kind  = ROW_TEXT; r->text = g_settings.syslink_code;
        r->text_len = sizeof g_settings.syslink_code; r->empty = "type a code";
        r++;
        if (LINK_HOSTS(g_link_mode)) {
            r->label = "Listing";
            r->help  = "Private: only friends you give the session code to can join. Public: listed"
                       " under Find a Game for everyone on this server.";
            r->kind  = ROW_CHOICE; r->choices = k_listing; r->ival = &g_link_listing;
            r++;
            if (g_link_listing == 1) {          /* (private: the code is the key) */
                r->label = "Session name";
                r->help  = "What Find a Game shows. Empty: " LAUNCHER_SESSION_NAME ".";
                r->kind  = ROW_TEXT; r->text = g_settings.online_name;
                r->text_len = NET_SESSION_NAME_MAX + 1; r->empty = LAUNCHER_SESSION_NAME;
                r++;
                r->label  = "Password";
                r->help   = "Friends type it to join through Find a Game; only its hash is kept, here"
                            " and at the server. Empty: none.";
                r->kind   = ROW_ACTION; r->action = ACT_PASSWORD; r->empty = "none";
                r++;
            }
        }
        r = add_start_row(r);
        g_link_count = (int)(r - g_link_rows);
        return;
    }

    if (LINK_JOINS(g_link_mode)) {
        r->label = "Host's address";
        r->help  = "What the host gave you, like 81.2.3.4 or a name, with :port if"
                   " theirs is not the port below. Type it, or " LAUNCHER_PASTE_KEY " to paste.";
        r->kind  = ROW_TEXT; r->text = g_settings.syslink_host;
        r->text_len = sizeof g_settings.syslink_host; r->empty = "type the host's address";
        r++;
    }
    if (LINK_HOSTS(g_link_mode) || LINK_JOINS(g_link_mode)) {
        r->label = "Port";
        r->help  = LINK_HOSTS(g_link_mode)
                   ? "The UDP port friends join on. Change it only if something else"
                     " on this PC or your router already uses it."
                   : "The host's port, when their address does not end in one.";
        r->kind  = ROW_TEXT; r->text = g_port_text; r->text_len = sizeof g_port_text;
        r->digits = 1; r->empty = LINK_COOP(g_link_mode) ? "27620" : "27610";
        r++;
    }
    if (g_link_mode == LINK_HOST || g_link_mode == LINK_JOIN) {
        r->label = "Join code";
        r->help  = "Optional. Only consoles with the same code get in; empty lets in"
                   " anyone who has the address. Not case-sensitive.";
        r->kind  = ROW_TEXT; r->text = g_settings.syslink_code;
        r->text_len = sizeof g_settings.syslink_code; r->empty = "none";
        r++;
    }
    if (LINK_HOSTS(g_link_mode)) {
        r->label = "Open the router";
        r->help  = "Ask the router to forward the port to this PC (UPnP) while you"
                   " host, so friends on the internet can join. Friends on your own"
                   " network can join either way.";
        r->kind  = ROW_BOOL; r->ival = &g_settings.syslink_upnp;
        r++;
    }
    r = add_start_row(r);
    g_link_count = (int)(r - g_link_rows);
}

/* The port the host listens on as typed, or the default for anything that
 * is not a port. */
static int link_port(void)
{
    int p = atoi(g_port_text);

    return (p >= 1 && p <= 65535) ? p
         : LINK_COOP(g_link_mode) ? RECOMP_COOP_DEFAULT_PORT : RECOMP_SYSLINK_DEFAULT_PORT;
}

#ifndef LAUNCHER_NO_WIDESCREEN
/* Whether the file's own hor_plus, which settings_save keeps while the
 * switch is where it was found, gives this game a different camera from
 * the one the switch alone would. An older launcher's second switch left
 * such files behind -- widescreen on with the camera not widened, or the
 * camera widened with widescreen off -- and they are left meaning what
 * they meant. But with one switch there is nowhere else to see that, so
 * the row says so, and how to hand the camera back. */
static int camera_overridden(void)
{
    RecompWidescreen kept, alone;
    char factor[32];

    if (g_widescreen != g_settings.widescreen || g_settings.hor_plus < 0.0)
        return 0;
    snprintf(factor, sizeof factor, "%g", g_settings.hor_plus);
    recomp_widescreen_resolve_from(g_widescreen, factor, NULL,
                                   recomp_widescreen_title_mode(), -1, &kept);
    recomp_widescreen_resolve_from(g_widescreen, NULL, NULL,
                                   recomp_widescreen_title_mode(), -1, &alone);
    return kept.hor_plus != alone.hor_plus;
}
#endif

static const char *row_help(const Row *r)
{
#ifndef LAUNCHER_NO_WIDESCREEN
    if (r->ival == &g_widescreen && camera_overridden())
        return "The settings file sets the camera's width itself (hor_plus). Switch"
               " this off and on again to let the game decide.";
#endif
    return r->help;
}

static void row_value(const Row *r, char *out, size_t n)
{
    switch (r->kind) {
    case ROW_BOOL:
#ifndef LAUNCHER_NO_WIDESCREEN
        if (r->ival == &g_widescreen && camera_overridden()) {
            snprintf(out, n, "%s  (camera set in the settings file)",
                     *r->ival ? "On" : "Off");
            break;
        }
#endif
        snprintf(out, n, "%s", *r->ival ? "On" : "Off");
        break;
    case ROW_INT:
        if (r->ival == &g_settings.resolution_scale)
#ifdef LAUNCHER_SHOWCASE
            snprintf(out, n, *r->ival == 1 ? "Console  \xc2\xb7  640 \xc3\x97 480"
                                           : "%dx  \xc2\xb7  %d \xc3\x97 %d",
                     *r->ival, 640 * *r->ival, 480 * *r->ival);
#else
            snprintf(out, n, *r->ival == 1 ? "Console (640x480)" : "%dx (%dx%d)",
                     *r->ival, 640 * *r->ival, 480 * *r->ival);
#endif
        else if (*r->ival == 1)
            snprintf(out, n, "Off");
        else if (r->ival == &g_settings.frame_interp)
            snprintf(out, n, "%dx (%d frames a second)", *r->ival, 60 * *r->ival);
        else
            snprintf(out, n, "%dx", *r->ival);
        break;
    case ROW_CHOICE:
        if (r->ival == &g_link_mode)
            snprintf(out, n, "%s", link_mode_label(*r->ival));
        else if (r->ival == &g_link_via)
            snprintf(out, n, "%s", link_via_label(*r->ival));
        else if (r->ival == &g_frame_cap_index)
            snprintf(out, n, "%s", frame_cap_label(*r->ival));
        else
            snprintf(out, n, "%s", r->choices[*r->ival]);
        break;
    case ROW_ACTION:
        snprintf(out, n, "%s", r->action == ACT_PASSWORD && g_settings.online_pass_hash[0]
                               ? "Password set" : "");
        break;
    default:
        snprintf(out, n, "%s", r->text ? r->text : "");
        break;
    }
}

static void row_move(Row *r, int delta)
{
    switch (r->kind) {
    case ROW_BOOL:
        *r->ival = !*r->ival;
        break;
    case ROW_INT:
        *r->ival += delta;
        if (*r->ival < r->lo) *r->ival = r->lo;
        if (*r->ival > r->hi) *r->ival = r->hi;
        break;
    case ROW_CHOICE: {
        int n = 0;
        while (r->choices[n]) n++;
        *r->ival = (*r->ival + delta + n) % n;
        break;
    }
    default:
        break;
    }
}

static int row_can(const Row *r, int delta)
{
    switch (r->kind) {
    case ROW_INT:
        return delta < 0 ? *r->ival > r->lo : *r->ival < r->hi;
    case ROW_TEXT:
    case ROW_ACTION:
        return 0;                       /* typed or pressed, not stepped: no arrows */
    default:
        return 1;
    }
}

/* A key typed on a text row: printable characters go on the end, Backspace
 * takes one off. */
static void row_type(Row *r, unsigned ch)
{
    size_t len;

    if (r->kind != ROW_TEXT || !r->text)
        return;
    len = strlen(r->text);
    if (ch == 8) {
        if (len)
            r->text[len - 1] = '\0';
    } else if (ch >= 32 && ch < 127 && len + 1 < r->text_len &&
               (!r->digits || (ch >= '0' && ch <= '9'))) {
        r->text[len] = (char)ch;
        r->text[len + 1] = '\0';
    }
}

static void row_paste(Row *r)
{
    char text[256];
    const char *s;

    if (r->kind != ROW_TEXT || !lhost_paste(text, sizeof text))
        return;
    /* The first line only, and only what could have been typed. */
    for (s = text; *s && *s != '\r' && *s != '\n'; s++)
        row_type(r, (unsigned char)*s);
}

/* ------------------------------------------------------------- the title */

static char g_title_name[128] = "Xbox game";
static uint32_t g_title_id;
static char g_xbe_found[LAUNCHER_PATH]; /* empty: the game's files were not found */

#ifdef LAUNCHER_GAMES
/* The games (launcher_games.h): the one picked, where each one's program was
 * found -- empty for one that is not installed -- and whether the picked
 * one's settings are loaded (so leaving it saves them). */
static int  g_game;
static char g_game_home[LAUNCHER_GAMES_MAX][LAUNCHER_PATH];
static int  g_game_ready;
#endif

/* The program Play starts, as a file name: the picked game's, or the one
 * recomp_add_launcher was built for. */
static void game_exe_name(char *out, size_t n)
{
#ifdef LAUNCHER_GAMES
#ifdef _WIN32
    snprintf(out, n, "%s.exe", launcher_games[g_game].exe);
#else
    snprintf(out, n, "%s", launcher_games[g_game].exe);
#endif
#else
    snprintf(out, n, "%s", LAUNCHER_GAME_EXE);
#endif
}

/* The image it boots, and where its main.c says its files are. */
static const char *game_xbe_name(void)
{
#ifdef LAUNCHER_GAMES
    return launcher_games[g_game].xbe ? launcher_games[g_game].xbe : "default.xbe";
#else
    return LAUNCHER_GAME_XBE;
#endif
}

static const char *game_dir_rel(void)
{
#if defined(LAUNCHER_GAMES)
    return launcher_games[g_game].game_dir;
#elif defined(LAUNCHER_GAME_DIR)
    return LAUNCHER_GAME_DIR;
#else
    return NULL;
#endif
}

/* The folder the program is in: the picked game's, or this launcher's.
 * 0 when there is none (a game of the collection that is not installed). */
static int game_home(char *dir, size_t n)
{
#ifdef LAUNCHER_GAMES
    if (!g_game_home[g_game][0])
        return 0;
    snprintf(dir, n, "%s", g_game_home[g_game]);
    return 1;
#else
    if (!host_exe_path(dir, n))
        return 0;
    host_path_dirname(dir);
    return 1;
#endif
}

/* ------------------------------------------------- a self-building release */

/* A release made by tools/release/make_release.py has release.json beside
 * this launcher and no game: xboxrecomp-build (tools/builder) makes it from
 * the player's own disc, in their folder for this title. The launcher then
 * asks for the disc, runs the builder, draws its progress, and only after
 * that shows the settings and Play -- which start the game the builder put
 * in that folder. Without release.json nothing here changes anything. */
static int  g_release;
static char g_release_dir[LAUNCHER_PATH];
static char g_release_exe[128];
static char g_release_version[96];
static char g_user_dir[LAUNCHER_PATH];   /* where the builder builds it */

/* REL_DONE: built just now, and saying so until the player presses OK. */
typedef enum { REL_READY, REL_SETUP, REL_BUILDING, REL_DONE } RelState;
static RelState g_rel = REL_READY;
static int    g_rel_stale;              /* built, but by an older release */
static int    g_rel_moved;              /* built, but its files have gone */
static int    g_rel_relinking;          /* the job is a relink, not a build */
static char   g_source[LAUNCHER_PATH];  /* the disc: typed, picked or remembered */
static char   g_rel_error[2048];
static int    g_rel_unsupported;
static char   g_rel_note[200];
static double g_build_progress;
static char   g_build_label[96], g_build_detail[200];
static int    g_build_cancelled;
static uint64_t g_build_started, g_build_ms; /* lhost_ticks; how long it took */
static int    g_setup_sel;              /* 0 the path, 1 image, 2 folder, 3 build */

static int read_small_file(const char *path, char *buf, size_t n)
{
    FILE *f = fopen(path, "rb");
    size_t got;

    if (!f)
        return 0;
    got = fread(buf, 1, n - 1, f);
    fclose(f);
    buf[got] = '\0';
    return 1;
}

/* A string field of a flat JSON object, unescaped: enough for release.json,
 * the builder's own files and its progress lines, which this program and
 * xboxrecomp-build write. 0 if the key is missing or not a string. */
static int json_str(const char *text, const char *key, char *out, size_t n)
{
    char pat[96];
    const char *p;
    size_t k = 0;

    snprintf(pat, sizeof pat, "\"%s\"", key);
    p = strstr(text, pat);
    if (!p || !n)
        return 0;
    p += strlen(pat);
    while (*p == ' ' || *p == ':' || *p == '\t')
        p++;
    if (*p++ != '"')
        return 0;
    while (*p && *p != '"' && k + 1 < n) {
        char c = *p++;

        if (c == '\\' && *p) {
            c = *p++;
            if (c == 'n') c = '\n';
            else if (c == 't') c = ' ';
            else if (c == 'u') {            /* \uXXXX: kept only if ASCII */
                unsigned v = 0;
                int i;
                for (i = 0; i < 4 && *p; i++, p++)
                    v = v * 16 + (unsigned)(*p <= '9' ? *p - '0' : (*p | 32) - 'a' + 10);
                c = v < 0x80 ? (char)v : '?';
            }
        }
        out[k++] = c;
    }
    out[k] = '\0';
    return 1;
}

static double json_num(const char *text, const char *key)
{
    char pat[96];
    const char *p;

    snprintf(pat, sizeof pat, "\"%s\"", key);
    p = strstr(text, pat);
    if (!p)
        return 0.0;
    p += strlen(pat);
    while (*p == ' ' || *p == ':')
        p++;
    return atof(p);
}

/* Where xboxrecomp-build builds this title: the same rule as its
 * user_dir(), which owns it. */
static int release_user_dir(uint32_t id, char *out, size_t n)
{
    const char *dir = getenv("XBOXRECOMP_BUILD_DIR");
    const char *data = getenv("XDG_DATA_HOME");
    const char *home = getenv("HOME");

#if defined(_WIN32)
    const char *local = getenv("LOCALAPPDATA");

    (void)data; (void)home;
    if (dir && *dir)
        snprintf(out, n, "%s\\%08X", dir, id);
    else if (local && *local)
        snprintf(out, n, "%s\\xboxrecomp\\builds\\%08X", local, id);
    else
        return 0;
    return 1;
#endif
    if (dir && *dir)
        snprintf(out, n, "%s/%08X", dir, id);
#if defined(__APPLE__)
    else if (home && *home)
        snprintf(out, n, "%s/Library/Application Support/xboxrecomp/builds/%08X", home, id);
#endif
    else if (data && *data)
        snprintf(out, n, "%s/xboxrecomp/builds/%08X", data, id);
    else if (home && *home)
        snprintf(out, n, "%s/.local/share/xboxrecomp/builds/%08X", home, id);
    else
        return 0;
    return 1;
}

/* Whether the game folder still reaches every file. A folder the player
 * picked is linked, not copied (tools/builder, mirror_folder), so moving or
 * deleting it leaves links to nothing; the builder's game_intact is the same
 * test. On Windows the folders are junctions, and opening one follows it. */
static int game_intact(void)
{
    char path[LAUNCHER_PATH + 300];
    FILE *f;
#ifdef _WIN32
    WIN32_FIND_DATAA fd;
    HANDLE find, h;
    int ok = 1;
#else
    DIR *dir;
    struct dirent *e;
    struct stat st;
    int ok = 1;
#endif

    snprintf(path, sizeof path, "%s/game/default.xbe", g_user_dir);
    f = fopen(path, "rb");
    if (!f)
        return 0;
    fclose(f);
#ifndef _WIN32
    snprintf(path, sizeof path, "%s/game", g_user_dir);
    dir = opendir(path);
    if (!dir)
        return 0;
    while (ok && (e = readdir(dir)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        snprintf(path, sizeof path, "%s/game/%s", g_user_dir, e->d_name);
        ok = stat(path, &st) == 0;          /* follows the link */
    }
    closedir(dir);
    return ok;
#else
    snprintf(path, sizeof path, "%s/game/*", g_user_dir);
    find = FindFirstFileA(path, &fd);
    if (find == INVALID_HANDLE_VALUE)
        return 0;
    do {
        if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0)
            continue;
        snprintf(path, sizeof path, "%s/game/%s", g_user_dir, fd.cFileName);
        /* Backup semantics opens a folder; without OPEN_REPARSE_POINT the
         * junction is followed, and fails when what it named is gone. */
        h = CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
        ok = h != INVALID_HANDLE_VALUE;
        if (ok)
            CloseHandle(h);
    } while (ok && FindNextFileA(find, &fd));
    FindClose(find);
    return ok;
#endif
}

/* What the builder has left: ready, built by another release, built with
 * its files since moved, or not yet. */
static void release_status(void)
{
    char path[LAUNCHER_PATH + 32], text[4096], built[96], exe[LAUNCHER_PATH];
    FILE *f;

    g_rel_stale = g_rel_moved = 0;
    snprintf(path, sizeof path, "%s/source.json", g_user_dir);
    if (!g_source[0] && read_small_file(path, text, sizeof text))
        json_str(text, "path", g_source, sizeof g_source);
    snprintf(path, sizeof path, "%s/build.json", g_user_dir);
    if (!read_small_file(path, text, sizeof text) ||
        !json_str(text, "release_version", built, sizeof built)) {
        g_rel = REL_SETUP;
        return;
    }
    snprintf(exe, sizeof exe, "%s/%s", g_user_dir, g_release_exe);
    f = fopen(exe, "rb");
    if (f)
        fclose(f);
    if (f && strcmp(built, g_release_version) == 0) {
        g_rel = REL_READY;
        if (!game_intact()) {
            g_rel = REL_SETUP;
            g_rel_moved = 1;
        }
    } else {
        g_rel = REL_SETUP;
        g_rel_stale = 1;
    }
}

#if defined(__APPLE__)
static int g_rel_translocated;      /* run from a read-only copy: see below */

static int unquarantine_one(const char *path, const struct stat *st, int type, struct FTW *ftw)
{
    (void)st; (void)type; (void)ftw;
    removexattr(path, "com.apple.quarantine", XATTR_NOFOLLOW);
    return 0;
}

/* A Mac release is not signed with a Developer ID, so a downloaded one is
 * quarantined, every file of it, and macOS would refuse each tool the
 * build starts (the builder, zig, CMake, Python) as it started them. The
 * player has already chosen to open this application, so its own files
 * lose the flag here, as the xattr command in its README.txt would do.
 *
 * Opened where it was unpacked, before it has been moved, macOS runs it
 * from a translocated, read-only copy instead, which cannot be changed and
 * would not keep the change: the player is asked to move it first. */
static void release_unquarantine(void)
{
    static const char tail[] = "/Contents/Resources";
    char app[LAUNCHER_PATH], builder[LAUNCHER_PATH + 64];
    size_t n = strlen(g_release_dir);

    snprintf(builder, sizeof builder, "%s/bin/xboxrecomp-build", g_release_dir);
    if (getxattr(builder, "com.apple.quarantine", NULL, 0, 0, XATTR_NOFOLLOW) < 0)
        return;                                 /* nothing to do */
    if (n < sizeof tail || strcmp(g_release_dir + n - (sizeof tail - 1), tail) != 0)
        return;
    snprintf(app, sizeof app, "%.*s", (int)(n - (sizeof tail - 1)), g_release_dir);
    if (strstr(app, "/AppTranslocation/")) {
        g_rel_translocated = 1;
        return;
    }
    nftw(app, unquarantine_one, 32, FTW_PHYS);
}

/* What the player is told while it is translocated, instead of building. */
static int release_translocated_error(void)
{
    if (!g_rel_translocated)
        return 0;
    snprintf(g_rel_error, sizeof g_rel_error,
             "macOS is running this copy of %s from a temporary, read-only place, "
             "so it cannot build the game. Quit, move it to Applications (or any "
             "folder) in Finder, and open it again.", g_title_name);
    return 1;
}
#endif

static void release_init(void)
{
    char path[LAUNCHER_PATH + 32], text[8192], id[16];

    if (!host_exe_path(g_release_dir, sizeof g_release_dir))
        return;
    host_path_dirname(g_release_dir);
    snprintf(path, sizeof path, "%s/release.json", g_release_dir);
#if defined(__APPLE__)
    /* A Mac release is an application: this is Contents/MacOS, and the
     * release is in Contents/Resources (tools/release/make_release.py). */
    if (!read_small_file(path, text, sizeof text)) {
        size_t len = strlen(g_release_dir);
        if (len >= 6 && strcmp(g_release_dir + len - 6, "/MacOS") == 0) {
            snprintf(g_release_dir + len - 5, sizeof g_release_dir - (len - 5), "Resources");
            snprintf(path, sizeof path, "%s/release.json", g_release_dir);
        }
    }
#endif
    if (!read_small_file(path, text, sizeof text) ||
        !json_str(text, "title_id", id, sizeof id) ||
        !json_str(text, "exe", g_release_exe, sizeof g_release_exe))
        return;
    g_release = 1;
#ifdef _WIN32
    /* release.json names the target; Windows names its file .exe. */
    if (strlen(g_release_exe) + 5 <= sizeof g_release_exe)
        strcat(g_release_exe, ".exe");
#endif
    g_title_id = (uint32_t)strtoul(id, NULL, 16);
    json_str(text, "title_name", g_title_name, sizeof g_title_name);
    json_str(text, "version", g_release_version, sizeof g_release_version);
    if (!release_user_dir(g_title_id, g_user_dir, sizeof g_user_dir)) {
        g_rel = REL_SETUP;
        snprintf(g_rel_error, sizeof g_rel_error,
                 "There is no home folder to build the game in (HOME is not set).");
        return;
    }
    release_status();
#if defined(__APPLE__)
    release_unquarantine();
    if (g_rel != REL_READY)
        release_translocated_error();
#endif
}

/* The name and id out of the game's own XBE, so the launcher says what it
 * launches without being told at build time -- and, more to the point, so
 * it writes the settings file the game will read, which is named after the
 * title id. A launcher that cannot find the XBE writes default.conf, which
 * the game never reads, so every setting chosen here would quietly do
 * nothing.
 *
 * Looked for exactly where the game's find_game() looks, in its order:
 * RECOMP_GAME_DIR alone if it is set; on macOS, from inside an application
 * bundle, a "game" folder beside the bundle, then one in its Resources; else
 * a "game" folder beside the executable, else the title's YOUR_GAME_DIR
 * (LAUNCHER_GAME_DIR, read out of its main.c by recomp_add_launcher), else
 * that one level up, for a single-configuration build -- all relative to
 * this executable, not the working directory, as the game's are. And the
 * XBE read is the one the game boots (LAUNCHER_GAME_XBE): a disc whose
 * default.xbe only picks a language has the title's id there but no name. */
static int read_cert(const char *xbe)
{
    FILE *f = fopen(xbe, "rb");
    unsigned char head[0x200], cert[0xA4];
    uint32_t cert_va, base_va, off;

    if (!f)
        return 0;
    if (fread(head, 1, sizeof head, f) != sizeof head) { fclose(f); return 0; }
    base_va = *(uint32_t *)(head + 0x0104);
    cert_va = *(uint32_t *)(head + 0x0118);
    if (cert_va < base_va) { fclose(f); return 0; }
    off = cert_va - base_va;
    if (fseek(f, (long)off, SEEK_SET) != 0 ||
        fread(cert, 1, sizeof cert, f) != sizeof cert) { fclose(f); return 0; }
    fclose(f);

    g_title_id = *(uint32_t *)(cert + 0x08);
    {   /* wszTitleName: 40 UTF-16 units at +0x0C, padded not terminated */
        int j, k = 0;
        for (j = 0; j < 40 && k < (int)sizeof g_title_name - 1; j++) {
            unsigned c = cert[0x0C + j * 2] | (cert[0x0C + j * 2 + 1] << 8);
            if (!c) break;
            if (c < 0x80) g_title_name[k++] = (char)c;
        }
        while (k > 0 && g_title_name[k - 1] == ' ') k--;
        g_title_name[k] = '\0';
        if (!k) snprintf(g_title_name, sizeof g_title_name, "Xbox game");
    }
    lhost_full_path(xbe, g_xbe_found, sizeof g_xbe_found);
    return 1;
}

static void read_title(void)
{
    const char *env = getenv("RECOMP_GAME_DIR"), *rel = game_dir_rel(), *x = game_xbe_name();
    char dir[LAUNCHER_PATH], xbe[LAUNCHER_PATH * 2 + 64], app[LAUNCHER_PATH];

    /* A release's game is the one its builder made; until there is one, the
     * name and id are release.json's. */
    if (g_release) {
        snprintf(xbe, sizeof xbe, "%s/game/%s", g_user_dir, x);
        read_cert(xbe);
        return;
    }

    /* Set means only this, as it does for the game: finding the XBE
     * somewhere else would name a settings file for a different copy.
     * Forward slashes throughout, which Windows takes as well. */
    if (env && *env) {
        snprintf(xbe, sizeof xbe, "%s/%s", env, x);
        read_cert(xbe);
        return;
    }

#ifndef LAUNCHER_GAMES
    if (host_app_bundle_dir(app, sizeof app)) {
        snprintf(dir, sizeof dir, "%s", app);
        host_path_dirname(dir);
        snprintf(xbe, sizeof xbe, "%s/game/%s", dir, x);
        if (read_cert(xbe))
            return;
        snprintf(xbe, sizeof xbe, "%s/Contents/Resources/game/%s", app, x);
        if (read_cert(xbe))
            return;
    }
#else
    (void)app;
#endif

    /* Beside the program: this launcher's folder, or the picked game's. */
    if (!game_home(dir, sizeof dir))
        return;

    snprintf(xbe, sizeof xbe, "%s/game/%s", dir, x);
    if (read_cert(xbe))
        return;
    if (rel && *rel) {
        snprintf(xbe, sizeof xbe, "%s/%s/%s", dir, rel, x);
        if (read_cert(xbe))
            return;
        if (strncmp(rel, "../", 3) == 0) {
            snprintf(xbe, sizeof xbe, "%s/%s/%s", dir, rel + 3, x);
            read_cert(xbe);
        }
    }
}

/* ------------------------------------------------------------- capture */

/* What is pressed right now, as a source string, or NULL. Reads the pad
 * and the keyboard together: which one a person reaches for is the
 * answer to "what do you want this to be", and asking them to say first
 * is a question with no purpose.
 *
 * Sticks count as four directions rather than two axes, because that is
 * what the file binds and what a person means when they push one. */
static const char *capture_pad(int pad_index)
{
    static char out[BIND_SOURCE_LEN];
    RecompPadState st;
    static const struct { uint16_t mask; const char *name; } k_buttons[] = {
        { RECOMP_PAD_A, "a" }, { RECOMP_PAD_B, "b" },
        { RECOMP_PAD_X, "x" }, { RECOMP_PAD_Y, "y" },
        { RECOMP_PAD_LEFT_SHOULDER, "lshoulder" },
        { RECOMP_PAD_RIGHT_SHOULDER, "rshoulder" },
        { RECOMP_PAD_START, "start" }, { RECOMP_PAD_BACK, "back" },
        { RECOMP_PAD_LEFT_THUMB, "lthumb" },
        { RECOMP_PAD_RIGHT_THUMB, "rthumb" },
        { RECOMP_PAD_DPAD_UP, "dpad_up" },
        { RECOMP_PAD_DPAD_DOWN, "dpad_down" },
        { RECOMP_PAD_DPAD_LEFT, "dpad_left" },
        { RECOMP_PAD_DPAD_RIGHT, "dpad_right" },
        { 0, NULL }
    };
    const int16_t push = 22000;           /* well past any resting stick */
    int i;

    if (!recomp_pad_read(pad_index, &st))
        return NULL;

    for (i = 0; k_buttons[i].name; i++)
        if (st.buttons & k_buttons[i].mask) {
            snprintf(out, sizeof out, "pad:%s", k_buttons[i].name);
            return out;
        }
    if (st.left_trigger > 160)  { snprintf(out, sizeof out, "pad:lt"); return out; }
    if (st.right_trigger > 160) { snprintf(out, sizeof out, "pad:rt"); return out; }

    if (st.lx >  push) { snprintf(out, sizeof out, "pad:lx+"); return out; }
    if (st.lx < -push) { snprintf(out, sizeof out, "pad:lx-"); return out; }
    if (st.ly >  push) { snprintf(out, sizeof out, "pad:ly+"); return out; }
    if (st.ly < -push) { snprintf(out, sizeof out, "pad:ly-"); return out; }
    if (st.rx >  push) { snprintf(out, sizeof out, "pad:rx+"); return out; }
    if (st.rx < -push) { snprintf(out, sizeof out, "pad:rx-"); return out; }
    if (st.ry >  push) { snprintf(out, sizeof out, "pad:ry+"); return out; }
    if (st.ry < -push) { snprintf(out, sizeof out, "pad:ry-"); return out; }
    return NULL;
}

/* The key names the runtime knows by name; everything else is a letter
 * or a digit and spells itself. Escape is not offered: it is how a
 * person gets out of the capture. */
static const struct { int key; const char *name; } k_named_keys[] = {
    { LKEY_RETURN, "RETURN" }, { LKEY_BACK, "BACK" }, { LKEY_SPACE, "SPACE" },
    { LKEY_TAB, "TAB" }, { LKEY_UP, "UP" }, { LKEY_DOWN, "DOWN" },
    { LKEY_LEFT, "LEFT" }, { LKEY_RIGHT, "RIGHT" },
    { LKEY_LSHIFT, "LSHIFT" }, { LKEY_RSHIFT, "RSHIFT" },
    { LKEY_LCTRL, "LCTRL" }, { LKEY_RCTRL, "RCTRL" },
    { 0, NULL }
};

static const char *capture_key(void)
{
    static char out[BIND_SOURCE_LEN];
    int i, vk;

    for (i = 0; k_named_keys[i].name; i++)
        if (lhost_key_held(k_named_keys[i].key)) {
            snprintf(out, sizeof out, "key:%s", k_named_keys[i].name);
            return out;
        }
    for (vk = 'A'; vk <= 'Z'; vk++)
        if (lhost_key_held(vk)) {
            snprintf(out, sizeof out, "key:%c", (char)vk);
            return out;
        }
    for (vk = '0'; vk <= '9'; vk++)
        if (lhost_key_held(vk)) {
            snprintf(out, sizeof out, "key:%c", (char)vk);
            return out;
        }
    return NULL;
}

/* The name a "mouse:" source gives each LMOUSE_* button. */
static const char *mouse_source(int button)
{
    switch (button) {
    case LMOUSE_LEFT:   return "mouse:left";
    case LMOUSE_RIGHT:  return "mouse:right";
    case LMOUSE_MIDDLE: return "mouse:middle";
    case LMOUSE_X1:     return "mouse:x1";
    case LMOUSE_X2:     return "mouse:x2";
    default:            return NULL;
    }
}

/* The control the selected row binds, or -1 on a head row. */
static int capture_control(void)
{
    int k = g_bind_top + g_sel - BIND_HEAD_ROWS;

    return (k >= 0 && k < BIND_CONTROLS) ? k : -1;
}

/* Nothing at all held. Entering the capture with A still down would
 * otherwise bind A to whatever the person was trying to rebind. */
static int everything_released(int pad_index)
{
    return capture_pad(pad_index) == NULL && capture_key() == NULL &&
           !lhost_key_held(LKEY_ESCAPE);
}

static void capture_tick(void)
{
    const BindPort *bp = &g_bind.port[g_bind_port];
    int pad = bp->device == BIND_DEV_PAD ? bp->pad : 0;
    const char *got;

    if (!g_capture_armed) {
        g_capture_armed = everything_released(pad);
        return;
    }
    if (lhost_key_held(LKEY_ESCAPE)) {
        g_capturing = 0;
        return;
    }
    got = (g_bind_col == 0) ? capture_pad(pad) : capture_key();
    if (!got)
        return;

    {
        int k = capture_control();

        if (k >= 0) {
            char *dst = (g_bind_col == 0) ? g_bind.port[g_bind_port].pad_src[k]
                                          : g_bind.port[g_bind_port].key_src[k];
            snprintf(dst, BIND_SOURCE_LEN, "%s", got);
            g_bind_dirty = 1;
        }
    }
    g_capturing = 0;
}

/* A mouse button while a binding waits for its answer. In the keyboard
 * and mouse column it is the answer, whichever button; in the pad column
 * it is not something a pad can do, so it gives up, as Escape does. The
 * press that started the capture arrived before it did, and a button
 * still held from it sends no second press, so it cannot bind itself. */
static int capture_mouse(int button)
{
    const char *got = mouse_source(button);
    int k = capture_control();

    if (!g_capturing)
        return 0;
    if (!g_capture_armed)
        return 1;                       /* still waiting for a clean start */
    if (g_bind_col == 1 && got && k >= 0) {
        snprintf(g_bind.port[g_bind_port].key_src[k], BIND_SOURCE_LEN, "%s", got);
        g_bind_dirty = 1;
    }
    g_capturing = 0;
    return 1;
}

/* ------------------------------------------------------------ persistence */

#if defined(LAUNCHER_TITLE_DEFAULTS)
/* The title's own defaults (recomp_add_launcher(... DEFAULTS <file>)). */
extern const char *const recomp_title_bindings[];
extern const char *const recomp_title_settings[];
#endif

/* Before anything reads a default: the settings and the bindings both
 * start from the title's. */
static void title_defaults(void)
{
#if defined(LAUNCHER_GAMES)
    recomp_title_defaults_install(launcher_games[g_game].bindings,
                                  launcher_games[g_game].settings);
#elif defined(LAUNCHER_TITLE_DEFAULTS)
    recomp_title_defaults_install(recomp_title_bindings, recomp_title_settings);
#endif
}

static void settings_load(void)
{
    char path[1024];

    title_defaults();
    recomp_settings_defaults(&g_settings);
    if (recomp_settings_path(g_title_id, path, sizeof path))
        recomp_settings_read(path, &g_settings);

    g_widescreen = g_settings.widescreen;
    k_frame_caps = recomp_title_keeps_time() ? k_frame_caps_time : k_frame_caps_console;
    g_frame_cap_index = 0;
    {
        int i;
        for (i = 0; k_frame_caps[i]; i++)
            if (strcasecmp(g_settings.frame_cap, k_frame_caps[i]) == 0) {
                g_frame_cap_index = i;
                break;
            }
    }

#ifdef LAUNCHER_RENDERER_ROW
    {
        const char *const *v = renderer_vulkan_first() ? k_renderer_vk_values
                                                       : k_renderer_dx_values;
        g_renderer_index = 0;
        if (g_settings.renderer[0] && strcmp(g_settings.renderer, "auto") != 0 &&
            strcmp(g_settings.renderer, v[0]) != 0 && !strcmp(g_settings.renderer, v[1]))
            g_renderer_index = 1;
    }
#endif
    g_soften_index = 0;
    {
        int i;
        for (i = 0; k_soften_values[i]; i++)
            if (strcasecmp(g_settings.post_soften, k_soften_values[i]) == 0)
                g_soften_index = i;
    }

    g_link_mode = LINK_OFF;
    {
        int i;
        for (i = 0; k_link_modes[i]; i++)
            if (strcasecmp(g_settings.syslink, k_link_modes[i]) == 0)
                g_link_mode = i;
    }
    /* A pair set up by hand is left as it is unless the row is moved. */
    if (strcasecmp(g_settings.syslink, "udp") == 0)
        g_link_mode = LINK_BY_HAND;
    snprintf(g_port_text, sizeof g_port_text, "%d", g_settings.syslink_port);
#ifdef LAUNCHER_COOP
    if (strcasecmp(g_settings.coop, "host") == 0 || strcasecmp(g_settings.coop, "join") == 0) {
        g_link_mode = strcasecmp(g_settings.coop, "host") == 0 ? LINK_COOP_HOST : LINK_COOP_JOIN;
        snprintf(g_port_text, sizeof g_port_text, "%d", g_settings.coop_port);
    }
#endif
    g_link_via = strcasecmp(g_settings.online_via, "server") == 0 ? 1 : 0;
    g_link_listing = strcasecmp(g_settings.online_listing, "public") == 0 ? 1 : 0;
    build_link_rows();
}

/* Where the bindings are kept. In a launcher of several games each has its
 * own, titles/<id>.input.json in the per-user settings folder, which its
 * game reads first (input_bindings.c); until it has one, the shared file
 * is read for it -- a key changed for one game must not change another's. */
static int bindings_path(char *path, size_t n, int for_save)
{
#ifdef LAUNCHER_GAMES
    char dir[600];

    if (g_title_id && recomp_config_user_dir(dir, sizeof dir)) {
        FILE *f;
#ifdef _WIN32
        snprintf(path, n, "%s\\titles\\%08X.input.json", dir, g_title_id);
#else
        snprintf(path, n, "%s/titles/%08X.input.json", dir, g_title_id);
#endif
        if (for_save)
            return 1;
        if ((f = fopen(path, "rb")) != NULL) {
            fclose(f);
            return 1;
        }
    }
#else
    (void)for_save;
#endif
    return bind_config_path(path, n);
}

static void bindings_load(void)
{
    char path[1024];

    title_defaults();
    bind_defaults(&g_bind);
    if (bindings_path(path, sizeof path, 0))
        bind_load(path, &g_bind);
    recomp_pad_set_api(g_bind.pad_api == BIND_PAD_API_XINPUT
                       ? RECOMP_PAD_API_XINPUT : RECOMP_PAD_API_SDL);
    g_bind_dirty = 0;
}

static void bindings_save(void)
{
    char path[1024];

    if (g_bind_dirty && bindings_path(path, sizeof path, 1))
        if (bind_save(path, &g_bind))
            g_bind_dirty = 0;
}

static int settings_save(void)
{
    char path[1024];

#ifdef LAUNCHER_NO_WIDESCREEN
    /* Not offered, so not left on by an older file either. */
    g_settings.widescreen = 0;
    g_settings.hor_plus = 0.0;
#else
    /* The file holds more than the switch: how far the camera is widened
     * and which register its projection is in. Neither is asked for here --
     * a player should not have to know that 0.75 is (4/3)/(16/9), nor have
     * any way to choose a per-game constant -- and neither is overwritten
     * unless the switch was moved, so a value set by hand in the file
     * survives every Play. */
    recomp_settings_set_widescreen(&g_settings, g_widescreen);
#endif
#ifdef LAUNCHER_RENDERER_ROW
    snprintf(g_settings.renderer, sizeof g_settings.renderer, "%s",
             g_renderer_index == 0 ? "auto"
             : (renderer_vulkan_first() ? k_renderer_vk_values : k_renderer_dx_values)[1]);
#endif
    snprintf(g_settings.frame_cap, sizeof g_settings.frame_cap, "%s",
             k_frame_caps[g_frame_cap_index]);
    snprintf(g_settings.post_soften, sizeof g_settings.post_soften, "%s",
             k_soften_values[g_soften_index]);
    snprintf(g_settings.online_via, sizeof g_settings.online_via, "%s", k_link_via[g_link_via ? 1 : 0]);
    snprintf(g_settings.online_listing, sizeof g_settings.online_listing, "%s",
             g_link_listing ? "public" : "private");
    if (LINK_COOP(g_link_mode)) {
        /* Co-op and System Link are not both on: the co-op game is the
         * split screen, on every machine. */
        snprintf(g_settings.syslink, sizeof g_settings.syslink, "off");
        snprintf(g_settings.coop, sizeof g_settings.coop, "%s",
                 g_link_mode == LINK_COOP_HOST ? "host" : "join");
        g_settings.coop_port = link_port();
    } else {
        snprintf(g_settings.coop, sizeof g_settings.coop, "off");
        if (g_link_mode != LINK_BY_HAND)
            snprintf(g_settings.syslink, sizeof g_settings.syslink, "%s",
                     k_link_modes[g_link_mode]);
        g_settings.syslink_port = link_port();
    }

    if (!recomp_settings_path(g_title_id, path, sizeof path))
        return 0;
    return recomp_settings_write(path, &g_settings);
}

/* ---------------------------------------------------------------- launch */

/* ------------------------------------------------------------- updates */

/* An install with an updater beside the launcher gets an Updates tile
 * (launcher_showcase.inc). Timeslip's tools\install_windows.ps1 writes
 * update.ps1 there; it does everything and this only runs it and shows what it
 * says. `update.ps1 -Check` prints one line -- "available <tag> <commit>",
 * "current <tag> <commit>", "none" (no release yet) or "error <why>" -- and
 * `update.ps1` moves to the newest GitHub release, builds it again from the
 * player's disc and reinstalls, printing "== <phase>" lines between its
 * detail. A self-building release has its builder's job instead (one job at
 * a time) and no updater. Windows only so far. */
typedef enum { UPD_OFF, UPD_CHECKING, UPD_CURRENT, UPD_AVAILABLE, UPD_NONE, UPD_ERROR,
               UPD_RUNNING, UPD_DONE, UPD_FAILED } UpdState;
static UpdState g_upd = UPD_OFF;
static UpdState g_upd_answer;                 /* what the check said, until it ends */
static char g_upd_script[LAUNCHER_PATH + 32];
static char g_upd_tag[64], g_upd_error[400], g_upd_phase[160], g_upd_detail[300];
static double g_upd_progress;
static int g_upd_cancelled;
#ifdef LAUNCHER_GAMES
static int g_upd_redo;               /* a game was picked while a check ran */
#endif

static int upd_start(int check)
{
#ifdef _WIN32
    static char ps[LAUNCHER_PATH];
    const char *root = getenv("SystemRoot");
    const char *argv[8];
    int n = 0;

    snprintf(ps, sizeof ps, "%s\\System32\\WindowsPowerShell\\v1.0\\powershell.exe",
             root && *root ? root : "C:\\Windows");
    argv[n++] = ps;
    argv[n++] = "-NoProfile";
    argv[n++] = "-ExecutionPolicy";
    argv[n++] = "Bypass";
    argv[n++] = "-File";
    argv[n++] = g_upd_script;
    if (check)
        argv[n++] = "-Check";
    argv[n] = NULL;
    return lhost_job_start(argv);
#else
    (void)check;
    return 0;
#endif
}

static void upd_check(void)
{
    g_upd_answer = UPD_ERROR;
    snprintf(g_upd_error, sizeof g_upd_error, "The updater gave no answer.");
    if (upd_start(1)) {
        g_upd = UPD_CHECKING;
    } else {
        g_upd = UPD_ERROR;
        snprintf(g_upd_error, sizeof g_upd_error, "The updater could not be started.");
    }
}

static void upd_init(void)
{
#ifdef _WIN32
    char dir[LAUNCHER_PATH], old[LAUNCHER_PATH + 16];
    FILE *f;
    size_t n;

    if (g_release || !host_exe_path(dir, sizeof dir))
        return;
    /* The launcher an update swapped out (tools\install_windows.ps1 renames
     * a running one aside): gone once it no longer runs. */
    n = strlen(dir);
    if (n > 4 && _stricmp(dir + n - 4, ".exe") == 0) {
        snprintf(old, sizeof old, "%.*s.old.exe", (int)(n - 4), dir);
        DeleteFileA(old);
    }
    host_path_dirname(dir);
#ifdef LAUNCHER_GAMES
    /* The picked game's install, whose updater it is. */
    if (!game_home(dir, sizeof dir))
        return;
#endif
    snprintf(g_upd_script, sizeof g_upd_script, "%s\\update.ps1", dir);
    f = fopen(g_upd_script, "rb");
    if (!f)
        return;
    fclose(f);
    upd_check();
#endif
}

/* How far along the update is, from the phase it says it is in. */
static double upd_progress_of(const char *phase)
{
    if (!strncmp(phase, "Asking", 6))      return 0.04;
    if (!strncmp(phase, "Downloading", 11)) return 0.10;
    if (!strncmp(phase, "Recompiling", 11)) return 0.20;
    if (!strncmp(phase, "Installing", 10))  return 0.92;
    if (!strncmp(phase, "Updated", 7))      return 1.0;
    return g_upd_progress;
}

static void upd_tick(void)
{
    char line[1024];
    int n = 0, code;

    if (g_upd != UPD_CHECKING && g_upd != UPD_RUNNING)
        return;
    while (n++ < 64 && lhost_job_line(line, sizeof line)) {
        if (g_upd == UPD_CHECKING) {
            char word[16] = "", tag[64] = "";
            if (sscanf(line, "%15s %63s", word, tag) < 1)
                continue;
            if (!strcmp(word, "available") || !strcmp(word, "current")) {
                g_upd_answer = word[0] == 'a' ? UPD_AVAILABLE : UPD_CURRENT;
                snprintf(g_upd_tag, sizeof g_upd_tag, "%s", tag);
            } else if (!strcmp(word, "none")) {
                g_upd_answer = UPD_NONE;
            } else if (!strcmp(word, "error")) {
                g_upd_answer = UPD_ERROR;
                snprintf(g_upd_error, sizeof g_upd_error, "%s", line + 6);
            }
        } else if (!strncmp(line, "== ", 3)) {
            const char *stop = "The update stopped: ";
            if (!strncmp(line + 3, stop, strlen(stop)))
                snprintf(g_upd_error, sizeof g_upd_error, "%s", line + 3 + strlen(stop));
            else {
                snprintf(g_upd_phase, sizeof g_upd_phase, "%s", line + 3);
                g_upd_progress = upd_progress_of(g_upd_phase);
                g_upd_detail[0] = '\0';
            }
        } else {
            const char *p = line;
            while (*p == ' ')
                p++;
            if (*p) {
                snprintf(g_upd_detail, sizeof g_upd_detail, "%s", p);
                /* While it builds, creep on with what it compiles. */
                if (g_upd_progress >= 0.20 && g_upd_progress < 0.88)
                    g_upd_progress += 0.0004;
            }
        }
    }
    code = lhost_job_status();
    if (code < 0)
        return;
    if (g_upd == UPD_CHECKING) {
        g_upd = g_upd_answer;
#ifdef LAUNCHER_GAMES
        /* Another game was picked while it asked: ask for that one. */
        if (g_upd_redo) {
            g_upd_redo = 0;
            g_upd = UPD_OFF;
            upd_init();
        }
#endif
        return;
    }
    if (code == 0 && !g_upd_error[0]) {
        g_upd = UPD_DONE;
        g_upd_progress = 1.0;
    } else {
        g_upd = UPD_FAILED;
        if (g_upd_cancelled)
            snprintf(g_upd_error, sizeof g_upd_error,
                     "Cancelled. The installed game is the one you had.");
        else if (!g_upd_error[0])
            snprintf(g_upd_error, sizeof g_upd_error, "The updater stopped (exit %d).", code);
    }
}

/* The Updates tile, activated: install what is out, or ask again. */
static void upd_activate(void)
{
    if (g_upd == UPD_AVAILABLE) {
        g_upd_error[0] = g_upd_detail[0] = '\0';
        snprintf(g_upd_phase, sizeof g_upd_phase, "Starting");
        g_upd_progress = 0.0;
        g_upd_cancelled = 0;
        if (upd_start(0))
            g_upd = UPD_RUNNING;
        else {
            g_upd = UPD_FAILED;
            snprintf(g_upd_error, sizeof g_upd_error, "The updater could not be started.");
        }
    } else if (g_upd == UPD_CURRENT || g_upd == UPD_NONE || g_upd == UPD_ERROR) {
        upd_check();
    }
}

/* After an update: this launcher again, the new one now. */
static void upd_restart(void)
{
    char exe[LAUNCHER_PATH], dir[LAUNCHER_PATH];

    if (host_exe_path(exe, sizeof exe)) {
        snprintf(dir, sizeof dir, "%s", exe);
        host_path_dirname(dir);
        if (lhost_launch(exe, dir)) {
            lhost_close();
            return;
        }
    }
    g_upd = UPD_CURRENT;
}

static int launch_game(void)
{
    char exe[LAUNCHER_PATH + 64], dir[LAUNCHER_PATH];

    /* A release's game is in the player's folder, beside its game files. */
    if (g_release) {
        snprintf(exe, sizeof exe, "%s/%s", g_user_dir, g_release_exe);
        return lhost_launch(exe, g_user_dir);
    }

    /* Beside this executable, whatever the working directory is: a
     * shortcut on a desktop must work as well as a double-click. In a
     * launcher of several games, in the picked one's folder. */
    {
        char name[160];

        if (!game_home(dir, sizeof dir))
            return 0;
        game_exe_name(name, sizeof name);
#ifdef _WIN32
        snprintf(exe, sizeof exe, "%s\\%s", dir, name);
#else
        snprintf(exe, sizeof exe, "%s/%s", dir, name);
#endif
    }
    return lhost_launch(exe, dir);
}

/* ------------------------------------------------------------------- pad */

/* A pad held in a direction should repeat, but not instantly and not at
 * the polling rate, or one nudge runs the value to its end. */
typedef struct PadNav {
    uint16_t last;
    uint64_t held_since, last_repeat;
    int      last_dir_x, last_dir_y;
} PadNav;

static PadNav g_pad;

#define PAD_REPEAT_DELAY 380
#define PAD_REPEAT_RATE  110

static int pad_axis(int16_t v)
{
    const int16_t dead = 16000;
    return v > dead ? 1 : (v < -dead ? -1 : 0);
}

/* Fills dx/dy/accept/cancel/tab with edges: each is non-zero for one
 * frame per press, or repeatedly while a direction is held. */
static int pad_poll(int *dx, int *dy, int *accept, int *cancel, int *tab)
{
    RecompPadState st;
    uint64_t now = lhost_ticks();
    uint16_t b;
    int x, y, i, connected = 0;

    *dx = *dy = *accept = *cancel = *tab = 0;

    memset(&st, 0, sizeof st);
    for (i = 0; i < RECOMP_PAD_SLOTS; i++)
        if (recomp_pad_read(i, &st)) { connected = 1; break; }
    if (!connected) {
        g_pad.last = 0;
        return 0;
    }

    b = st.buttons;
    x = pad_axis(st.lx);
    y = -pad_axis(st.ly);                          /* screen y grows downward */
    if (b & RECOMP_PAD_DPAD_LEFT)  x = -1;
    if (b & RECOMP_PAD_DPAD_RIGHT) x = 1;
    if (b & RECOMP_PAD_DPAD_UP)    y = -1;
    if (b & RECOMP_PAD_DPAD_DOWN)  y = 1;

    if (x != g_pad.last_dir_x || y != g_pad.last_dir_y) {
        g_pad.last_dir_x = x;
        g_pad.last_dir_y = y;
        g_pad.held_since = now;
        g_pad.last_repeat = now;
        *dx = x;
        *dy = y;
    } else if ((x || y) && now - g_pad.held_since > PAD_REPEAT_DELAY &&
               now - g_pad.last_repeat > PAD_REPEAT_RATE) {
        g_pad.last_repeat = now;
        *dx = x;
        *dy = y;
    }

    /* Buttons on the press, not the release. */
    if ((b & RECOMP_PAD_A) && !(g_pad.last & RECOMP_PAD_A)) *accept = 1;
    if ((b & RECOMP_PAD_B) && !(g_pad.last & RECOMP_PAD_B)) *cancel = 1;
    if ((b & RECOMP_PAD_RIGHT_SHOULDER) &&
        !(g_pad.last & RECOMP_PAD_RIGHT_SHOULDER)) *tab = 1;
    if ((b & RECOMP_PAD_LEFT_SHOULDER) &&
        !(g_pad.last & RECOMP_PAD_LEFT_SHOULDER)) *tab = -1;
    if ((b & RECOMP_PAD_START) && !(g_pad.last & RECOMP_PAD_START)) *accept = 1;

    g_pad.last = b;
    return 1;
}

/* ----------------------------------------------------------------- state */

#ifdef LAUNCHER_GAMES
/* ADVANCED: the renderer, opened from the Graphics panel (launcher_showcase.inc). */
typedef enum { TAB_VIDEO, TAB_INPUT, TAB_LINK, TAB_ABOUT, TAB_ADVANCED, TAB_COUNT } Tab;
static const char *const k_tab_names[TAB_COUNT] = { "VIDEO", "INPUT", "SYSTEM LINK", "ABOUT",
                                                    "ADVANCED" };
#else
typedef enum { TAB_VIDEO, TAB_INPUT, TAB_LINK, TAB_ABOUT, TAB_COUNT } Tab;
static const char *const k_tab_names[TAB_COUNT] = { "VIDEO", "INPUT", "SYSTEM LINK", "ABOUT" };
#endif

static Tab    g_tab;
static Tab    g_tab_from;
static double g_tab_t = 1.0;
static int    g_rows_on_tab;
static double g_pulse;
static int    g_pad_seen;

/* The list of settings rows on this tab, or NULL for a tab without one. */
static Row *tab_rows(int *count)
{
    if (g_tab == TAB_VIDEO) {
        *count = g_video_count;
        return g_video_rows;
    }
    if (g_tab == TAB_LINK) {
        *count = g_link_count;
        return g_link_rows;
    }
#ifdef LAUNCHER_GAMES
    if (g_tab == TAB_ADVANCED) {
        *count = g_adv_count;
        return g_adv_rows;
    }
#endif
    *count = 0;
    return NULL;
}

/* ---- the System Link tab's addresses ---- */

static void probe_thread(void)
{
    net_upnp_probe(&g_probe);
    lhost_publish(&g_probe_state, 2);
}

/* While the tab is showing: this PC's address, once, and -- for a host that
 * lets the router be asked -- the router's internet address, asked once on a
 * thread of its own, since a router that does not answer takes two seconds
 * to say so. Nothing is opened from here; the game does that while it hosts. */
static void link_tab_tick(void)
{
    if (!g_lan_addr[0] && !net_local_address(g_lan_addr, sizeof g_lan_addr))
        snprintf(g_lan_addr, sizeof g_lan_addr, "?");
    /* Only this thread moves it off 0, so asking and starting are one. */
    if (LINK_HOSTS(g_link_mode) && g_settings.syslink_upnp &&
        lhost_read(&g_probe_state) == 0) {
        lhost_publish(&g_probe_state, 1);
        if (!lhost_thread(probe_thread))
            lhost_publish(&g_probe_state, 0);
    }
}

/* What a host tells its friends: the internet address when the router gave
 * one, else this PC's address on its own network. */
/* What a player gives their friends: a host's address, or, through an
 * online server, the server and the session's code (anyone can). */
static int link_can_share(void)
{
    return LINK_VIA_SERVER ? g_settings.online_server[0] != 0 : LINK_HOSTS(g_link_mode);
}

static void link_share_address(char *out, size_t n)
{
    if (LINK_VIA_SERVER) {
        snprintf(out, n, "Server %s   Session code %s", g_settings.online_server,
                 g_settings.syslink_code[0] ? g_settings.syslink_code : "(none yet)");
        return;
    }
    if (g_settings.syslink_upnp && lhost_read(&g_probe_state) == 2 &&
        g_probe.state == NET_UPNP_FOUND)
        snprintf(out, n, "%s:%d", g_probe.external, link_port());
    else
        snprintf(out, n, "%s:%d", g_lan_addr, link_port());
}

static void copy_text(const char *s)
{
    if (lhost_copy(s))
        g_copied_until = lhost_ticks() + 1500;
}

/* After the mode row moved: the list is a different length now. */
static void link_rows_changed(void)
{
    build_link_rows();
    if (g_sel >= g_link_count)
        g_sel = g_link_count - 1;
}

static ThemeRect tab_rect(int i)
{
    ThemeRect r;
    r.w = 130;
    r.h = 40;
    r.x = 60 + i * (r.w + 14);
    r.y = 92;
    return r;
}

static ThemeRect row_rect(int i)
{
    ThemeRect r;
    r.x = g_row_x;
    r.y = g_row_y + i * g_row_pitch + (g_row_gap && i >= g_row_gap_at ? g_row_gap : 0);
    r.w = g_row_w;
    r.h = g_row_h;
    return r;
}

/* Where a row's arrows are drawn: theme_arrows puts the left one at this
 * box's left edge and the right one at its right edge. Drawing and clicking
 * both come from here -- the click test once kept its own numbers, which
 * put the drawn left arrow inside its "right" zone, so clicking it moved a
 * setting the wrong way. */
static ThemeRect arrows_rect(ThemeRect row)
{
    ThemeRect a = row;

    a.x = row.x + row.w - 46;
    a.w = 30;
    return a;
}

/* Which arrow a click at mx on this row means: -1 the left, +1 the right,
 * 0 neither. Each target is half the arrows' box, stretched outward -- the
 * left back to where the value column ends, the right out to the row's
 * edge -- so a 7-pixel triangle is not all there is to hit. */
static int hit_arrow(ThemeRect row, int mx)
{
    ThemeRect a = arrows_rect(row);
    int mid = a.x + a.w / 2;

#ifdef LAUNCHER_SHOWCASE
    /* The showcase's chevrons: the value sits between them (sc_row_arrows). */
    if (mx >= row.x + row.w - 340 && mx < row.x + row.w - 290)
        return -1;
    if (mx >= row.x + row.w - 44 && mx < row.x + row.w + 10)
        return 1;
    return 0;
#endif

    if (mx >= row.x + row.w - 60 && mx < mid)
        return -1;
    if (mx >= mid && mx < row.x + row.w)
        return 1;
    return 0;
}

static void set_tab(Tab t)
{
    if (t == g_tab)
        return;
    g_tab_from = g_tab;
    g_tab = t;
    g_tab_t = 0.0;
    g_sel = 0;
}

static void rows_for_tab(void)
{
    g_rows_on_tab = (g_tab == TAB_VIDEO) ? g_video_count
                  : (g_tab == TAB_INPUT) ? BIND_ROWS_VISIBLE
                  : (g_tab == TAB_LINK)  ? g_link_count
#ifdef LAUNCHER_GAMES
                  : (g_tab == TAB_ADVANCED) ? g_adv_count
#endif
                  : 0;
    if (g_sel >= g_rows_on_tab)
        g_sel = g_rows_on_tab ? g_rows_on_tab - 1 : 0;
}

/* Set (or, value NULL, remove) a variable for the game this starts: it is
 * started with this process's environment, and the runtime reads a
 * variable before the settings file (recomp_config_lookup). */
static void game_env(const char *name, const char *value)
{
#ifdef _WIN32
    SetEnvironmentVariableA(name, value);
#else
    if (value)
        setenv(name, value, 1);
    else
        unsetenv(name);
#endif
}

/* Start the game: alone, whatever Play Together is set to (System Link and
 * co-op off for this start; the settings file keeps the rows as they are),
 * or together, as the rows set it. */
static void do_play_now(int together)
{
    settings_save();
    bindings_save();
    if (!together) {
        game_env("RECOMP_SYSLINK", "off");
        game_env("RECOMP_LOCKSTEP_NET", "off");
    }
    if (launch_game())
        lhost_close();
}

/* PLAY: always a game alone. Play Together's own Start Game row starts the
 * game played together (start_together, below). */
static void do_play(void)
{
    if (dlg_open())
        return;
    do_play_now(0);
}

/* Start Game, pressed: what the session needs first -- through a server its
 * address and a code of four or more, directly a joiner's host address; the
 * row that is missing takes the selection and nothing starts -- then a
 * public host is listed (play_announces), then the game starts together. */
static void start_together(void)
{
    char *missing = NULL;
    int i;

    if (dlg_open() || g_link_mode == LINK_OFF)
        return;
    if (LINK_VIA_SERVER) {
        if (!g_settings.online_server[0])
            missing = g_settings.online_server;
        else if (strlen(g_settings.syslink_code) < 4)
            missing = g_settings.syslink_code;
    } else if (LINK_JOINS(g_link_mode) && !g_settings.syslink_host[0]) {
        missing = g_settings.syslink_host;
    }
    if (missing) {
        for (i = 0; i < g_link_count; i++)
            if (g_link_rows[i].text == missing)
                g_sel = i;
        return;
    }
    if (play_announces())
        return;
    do_play_now(1);
}

#ifdef LAUNCHER_SHOWCASE
static int sc_link_open(void);            /* launcher_showcase.inc: the Online panel is open */
#endif

/* Whether the System Link rows are the ones being shown and driven. */
static int link_rows_shown(void)
{
#ifdef LAUNCHER_SHOWCASE
    return sc_link_open();
#else
    return g_tab == TAB_LINK;
#endif
}

/* The input list is longer than the screen, so moving off either end
 * scrolls it rather than wrapping: a list that wraps from "A" to "right
 * stick press" is a list nobody can walk down. */
static void input_move(int dy)
{
    int k = g_bind_top + g_sel + dy;

    if (k < 0) k = 0;
    if (k >= BIND_TOTAL_ROWS) k = BIND_TOTAL_ROWS - 1;
    if (k < g_bind_top)
        g_bind_top = k;
    else if (k >= g_bind_top + BIND_ROWS_VISIBLE)
        g_bind_top = k - BIND_ROWS_VISIBLE + 1;
    g_sel = k - g_bind_top;
}

static void setup_nav(int dx, int dy, int accept, int cancel);

static void nav(int dx, int dy, int accept, int cancel, int tabdelta)
{
    if (dlg_open()) {
        dlg_nav(dx, dy, accept, cancel);
        return;
    }
    /* A row that is pressed (Find a Game, Password) takes the press that
     * would otherwise play or close the panel. */
    if (accept && link_rows_shown() && g_sel < g_link_count &&
        g_link_rows[g_sel].kind == ROW_ACTION) {
        link_action(g_link_rows[g_sel].action);
        return;
    }
    if (g_release && g_rel != REL_READY) {
        setup_nav(dx, dy, accept, cancel);
        return;
    }
#ifdef LAUNCHER_SHOWCASE
    if (sc_nav(dx, dy, accept, cancel, tabdelta))
        return;
#endif
    if (g_capturing) {
        /* While waiting for a press, nothing else means anything: the
         * press is the answer. Cancel is handled in capture_tick, which
         * watches Escape and the pad together. */
        if (cancel)
            g_capturing = 0;
        return;
    }
    if (tabdelta)
        set_tab((Tab)((g_tab + tabdelta + TAB_COUNT) % TAB_COUNT));

    if (g_tab == TAB_INPUT) {
        int k = g_bind_top + g_sel;

        if (dy) {
            input_move(dy);
            return;
        }
        if (k == BIND_ROW_PORT) {
            if (dx) {
                g_bind_port = (g_bind_port + dx + BIND_PORTS) % BIND_PORTS;
                g_bind_col = 0;
            }
        } else if (k == BIND_ROW_DEVICE) {
            if (dx) {
                /* One list, in the order a person would try them:
                 * the four pads, then the keyboard, then nothing. */
                BindPort *bp = &g_bind.port[g_bind_port];
                int cur = (bp->device == BIND_DEV_PAD) ? bp->pad
                        : (bp->device == BIND_DEV_KEYBOARD) ? BIND_PORTS
                        : BIND_PORTS + 1;

                cur = (cur + dx + BIND_PORTS + 2) % (BIND_PORTS + 2);
                if (cur < BIND_PORTS) {
                    bp->device = BIND_DEV_PAD;
                    bp->pad = cur;
                } else if (cur == BIND_PORTS) {
                    bp->device = BIND_DEV_KEYBOARD;
                    bp->pad = -1;
                } else {
                    bp->device = BIND_DEV_NONE;
                    bp->pad = -1;
                }
                g_bind_dirty = 1;
            }
        } else if (k == BIND_ROW_API) {
            if (dx || accept) {
                g_bind.pad_api = g_bind.pad_api == BIND_PAD_API_XINPUT
                                 ? BIND_PAD_API_SDL : BIND_PAD_API_XINPUT;
                recomp_pad_set_api(g_bind.pad_api == BIND_PAD_API_XINPUT
                                   ? RECOMP_PAD_API_XINPUT : RECOMP_PAD_API_SDL);
                g_bind_dirty = 1;
            }
        } else if (k == BIND_ROW_MOUSE) {
            if (dx || accept)
                g_settings.mouse_look = !g_settings.mouse_look;
        } else if (k == BIND_ROW_SENS) {
            g_settings.mouse_sensitivity += dx;
            if (g_settings.mouse_sensitivity < RECOMP_MOUSE_SENSITIVITY_MIN)
                g_settings.mouse_sensitivity = RECOMP_MOUSE_SENSITIVITY_MIN;
            if (g_settings.mouse_sensitivity > RECOMP_MOUSE_SENSITIVITY_MAX)
                g_settings.mouse_sensitivity = RECOMP_MOUSE_SENSITIVITY_MAX;
            /* Back to the default, the one value worth finding again. */
            if (accept)
                g_settings.mouse_sensitivity = RECOMP_MOUSE_SENSITIVITY_DEFAULT;
        } else if (k == BIND_ROW_RESET) {
            if (accept) {
                BindConfig d;

                /* This controller only: a person resetting controller 2
                 * has said nothing about the other three. */
                bind_defaults(&d);
                g_bind.port[g_bind_port] = d.port[g_bind_port];
                g_bind_dirty = 1;
            }
        } else {
            if (dx)
                g_bind_col = g_bind_col ? 0 : 1;
            if (accept) {
                g_capturing = 1;
                g_capture_armed = 0;    /* wait for the accept to be let go */
            }
        }
        if (cancel)
            lhost_close();
        return;
    }

    if (dy && g_rows_on_tab)
        g_sel = (g_sel + dy + g_rows_on_tab) % g_rows_on_tab;
    if (dx && g_rows_on_tab) {
        int count;
        Row *rows = tab_rows(&count);

        if (rows && g_sel < count) {
            row_move(&rows[g_sel], dx);
            if (g_tab == TAB_LINK)
                link_rows_changed();
        }
    }
    if (accept)
        do_play();
    if (cancel)
        lhost_close();
}

/* ------------------------------------------------------------------ draw */

/* A list of settings rows and the selected one's explanation under it, as
 * the Video and System Link tabs both show them: on one line, or wrapped
 * for the System Link tab's longer ones. Returns the y below. */
#ifdef LAUNCHER_SHOWCASE
static int sc_draw_rows(const Row *rows, int count, int wrap_help);   /* launcher_showcase.inc */
static void sc_draw_input(void);
static void sc_link_heading(ThemeRect r, const char *text);
#endif

static int draw_rows(const Row *rows, int count, int wrap_help)
{
    ThemeRect r;
    char value[160];
    int i;

#ifdef LAUNCHER_SHOWCASE
    return sc_draw_rows(rows, count, wrap_help);
#endif

    for (i = 0; i < count; i++) {
        const Row *row = &rows[i];
        ThemeRect rr = row_rect(i), lr, vr, ar;
        double lit = (i == g_sel) ? 1.0 : 0.0;
        int dim_value = 0;

        theme_panel(rr, lit);

        lr = rr; lr.x += 22; lr.w = 260;
        theme_text(lr, row->label, 13, 600,
                   lit > 0.5 ? THEME_TEXT : THEME_TEXT_DIM, THEME_LEFT);

        row_value(row, value, sizeof value);
        if (row->kind == ROW_TEXT) {
            /* A cursor on the row being typed into; the hint on an empty
             * one that is not. */
            if (lit > 0.5) {
                if ((int)(g_pulse * 6.0) % 2 == 0)
                    strncat(value, "_", sizeof value - strlen(value) - 1);
            } else if (!value[0] && row->empty) {
                snprintf(value, sizeof value, "%s", row->empty);
                dim_value = 1;
            }
        } else if (row->kind == ROW_ACTION && !value[0] && row->empty) {
            snprintf(value, sizeof value, "%s", row->empty);
            dim_value = 1;
        }
        vr = rr; vr.x += 300; vr.w = rr.w - 360;
        theme_text(vr, value, 13, 400,
                   (lit > 0.5 && !dim_value) ? THEME_GREEN : THEME_TEXT_DIM, THEME_LEFT);

        ar = arrows_rect(rr);
        if (row_can(row, -1) || row_can(row, 1))
            theme_arrows(ar, row_can(row, -1), row_can(row, 1), lit);
    }

    r.x = g_row_x + 2; r.y = g_row_y + count * g_row_pitch + 10;
    r.w = g_row_w - 4; r.h = 46;
    if (g_sel < count) {
        if (wrap_help)
            theme_text_wrapped(r, row_help(&rows[g_sel]), 11, THEME_TEXT_DIM);
        else
            theme_text(r, row_help(&rows[g_sel]), 11, 400, THEME_TEXT_DIM, THEME_LEFT);
    }
    return r.y + r.h;
}

static ThemeRect g_link_panel;          /* where the addresses are: a click copies */

/* How tall the box under the System Link rows is: a host's says more. */
static int link_box_h(void)
{
#ifdef LAUNCHER_SHOWCASE
    return LINK_HOSTS(g_link_mode) || LINK_VIA_SERVER ? 196 : 128;
#else
    return 230;
#endif
}

#ifdef LAUNCHER_SHOWCASE
#define LINK_HEADING(r, t) sc_link_heading(r, t)
#define LINK_PT 11
#define LINK_OFF_HEADING "PLAY OVER A NETWORK"     /* the row over it says System Link */
#else
#define LINK_HEADING(r, t) theme_text(r, t, 10, 700, THEME_GREEN, THEME_LEFT)
#define LINK_PT 12
#define LINK_OFF_HEADING "SYSTEM LINK"
#endif

static void draw_link(void)
{
    ThemeRect p, line;
    char text[320], share[96];
    int y = draw_rows(g_link_rows, g_link_count, 1) + 8;

    p.x = g_row_x; p.y = y; p.w = g_row_w;
    p.h = g_content_bottom - y;
    if (p.h > link_box_h()) p.h = link_box_h();
#ifdef LAUNCHER_SHOWCASE
    p.x -= 10; p.w += 20;                  /* as wide as a focused row's tint */
#endif
    g_link_panel = p;
    theme_panel(p, 0.25);
    line = p; line.x += 24; line.w -= 48; line.y += 16; line.h = 22;
#ifdef LAUNCHER_SHOWCASE
    line.x = p.x + 16; line.w = p.w - 32;
#endif

    if (LINK_VIA_SERVER) {
        int code_ok = strlen(g_settings.syslink_code) >= 4;

        LINK_HEADING(line, "THROUGH AN ONLINE SERVER");
        line.y += 30;
        snprintf(text, sizeof text, "Server         %s", g_settings.online_server[0]
                 ? g_settings.online_server : "not set: type its address above");
        theme_text(line, text, LINK_PT, 400, g_settings.online_server[0] ? THEME_TEXT : THEME_TEXT_DIM,
                   THEME_LEFT);
        line.y += 26;
        snprintf(text, sizeof text, "Session code   %s", code_ok ? g_settings.syslink_code
                 : "at least four characters, the same for everyone");
        theme_text(line, text, LINK_PT, 400, code_ok ? THEME_TEXT : THEME_TEXT_DIM, THEME_LEFT);
        line.y += 30;
        line.h = 70;
        snprintf(text, sizeof text,
                 "%s  Give your friends both; nobody opens a port. %s"
                 " No server yet? SET UP A SERVER, above the rows, shows how to run"
                 " one on Fly.io.",
                 lhost_ticks() < g_copied_until ? "Copied."
                 : LAUNCHER_COPY_KEY " or a click here copies them.",
                 g_link_mode == LINK_COOP_HOST
                 ? "Start your game first: you are controller 1, your friend controller 2."
                 : g_link_mode == LINK_COOP_JOIN
                 ? "The host starts their game first; you are controller 2 in their game."
                 : "Then host or join a game in the game's own System Link menu.");
        theme_text_wrapped(line, text, 11, THEME_TEXT_DIM);
    } else if (LINK_HOSTS(g_link_mode)) {
        int asked = g_settings.syslink_upnp;

        LINK_HEADING(line, "TELL YOUR FRIENDS");
        line.y += 30;
        snprintf(text, sizeof text, "On your network      %s:%d", g_lan_addr, link_port());
        theme_text(line, text, LINK_PT, 400, THEME_TEXT, THEME_LEFT);
        line.y += 26;

        if (!asked) {
            snprintf(text, sizeof text, "On the internet      only with UDP port %d forwarded"
                     " to this PC by hand, or over a virtual network", link_port());
        } else if (lhost_read(&g_probe_state) != 2) {
            snprintf(text, sizeof text, "On the internet      asking the router...");
        } else if (g_probe.state == NET_UPNP_FOUND) {
            snprintf(text, sizeof text, "On the internet      %s:%d   (the router is asked"
                     " to open it when the game starts)", g_probe.external, link_port());
        } else {
            snprintf(text, sizeof text, "On the internet      %s", g_probe.detail);
        }
        line.h = 40;
        theme_text_wrapped(line, text, LINK_PT,
                           (asked && lhost_read(&g_probe_state) == 2 &&
                            g_probe.state == NET_UPNP_FOUND)
                               ? THEME_TEXT : THEME_TEXT_DIM);
        line.y += 46;
        line.h = 60;
        link_share_address(share, sizeof share);
        snprintf(text, sizeof text,
                 g_link_mode == LINK_COOP_HOST
                 ? "%s  " LAUNCHER_FIREWALL " may ask to let the game through its"
                   " firewall the first time: allow it. You are controller 1 and your"
                   " friend controller 2 in one game, each seeing their own view:"
                   " pick its two-player mode together, as on one console."
                 : "%s  " LAUNCHER_FIREWALL " may ask to let the game through its"
                   " firewall the first time: allow it. Then host or join a game in"
                   " the game's own System Link menu.",
                 lhost_ticks() < g_copied_until ? "Copied."
                                                : LAUNCHER_COPY_KEY " or a click here copies it.");
        theme_text_wrapped(line, text, 11, THEME_TEXT_DIM);
    } else if (g_link_mode == LINK_COOP_JOIN) {
        LINK_HEADING(line, "JOINING CO-OP");
        line.y += 30; line.h = 120;
        theme_text_wrapped(line,
            "Ask the host for their address. Nothing needs opening on your router."
            " Your game starts from the host's saves and you are controller 2 in"
            " their game, with your own controller 1. Both copies must be the same"
            " build with the same Widescreen setting; the log beside the game says"
            " why if the host turns you away.",
            LINK_PT, THEME_TEXT_DIM);
    } else if (g_link_mode == LINK_JOIN) {
        LINK_HEADING(line, "JOINING");
        line.y += 30; line.h = 120;
        theme_text_wrapped(line,
            "Ask the host for their address, and the join code if they set one."
            " Nothing needs opening on your router. Start the game and open its"
            " System Link menu: games anyone in the session hosts appear there."
            " If none does, the log beside the game says whether the host answered.",
            LINK_PT, THEME_TEXT_DIM);
    } else {
        LINK_HEADING(line, LINK_OFF_HEADING);
        line.y += 30; line.h = 120;
        theme_text_wrapped(line, g_link_mode == LINK_BY_HAND
            ? "The settings file sets up a pair by hand (syslink = udp, with"
              " syslink_remote). Choose Host or Join here to replace it."
            : "Consoles linked together play in one game, as they did with a cable"
              " or a network switch. One player hosts the session, up to 15 more"
              " join it, from the same network or over the internet. Each needs"
              " their own copy of the game.",
            LINK_PT, THEME_TEXT_DIM);
    }
}

/* ------------------------------------------- a release's first-run screens */

/* Where they sit: under the plain launcher's title, or under the showcase's
 * header in its smaller window. */
#ifdef LAUNCHER_SHOWCASE
enum { SETUP_DESC_Y = 176, SETUP_DESC_H = 96, SETUP_PATH_Y = 284, SETUP_BTN_Y = 350,
       SETUP_LOW_Y = 420, SETUP_LOW_H = 128, SETUP_PANEL_Y = 182 };
#else
enum { SETUP_DESC_Y = 104, SETUP_DESC_H = 140, SETUP_PATH_Y = 270, SETUP_BTN_Y = 342,
       SETUP_LOW_Y = 416, SETUP_LOW_H = 290, SETUP_PANEL_Y = 130 };
#endif

static int hit_play(int mx, int my);

/* The path box and the three buttons under it. */
static ThemeRect setup_rect(int i)
{
    ThemeRect r;

    if (i == 0) {
        r.x = 60; r.y = SETUP_PATH_Y; r.w = g_cw - 120; r.h = 52;
        return r;
    }
#ifdef LAUNCHER_SHOWCASE
    /* The two choosers side by side; Build is the window's main button,
     * where Play is on the main screen. */
    if (i == 3) {
        r.x = g_cw - 60 - 200; r.y = g_ch - 68; r.w = 200; r.h = 46;
        return r;
    }
    r.w = (g_cw - 120 - 20) / 2; r.h = 46; r.y = SETUP_BTN_Y;
    r.x = 60 + (i - 1) * (r.w + 20);
    return r;
#endif
    r.w = (g_cw - 120 - 2 * 20) / 3;
    r.h = 46;
    r.y = SETUP_BTN_Y;
    r.x = 60 + (i - 1) * (r.w + 20);
    return r;
}

static int in_rect(ThemeRect r, int mx, int my)
{
    return mx >= r.x && mx < r.x + r.w && my >= r.y && my < r.y + r.h;
}

static void release_start_build(void)
{
    char exe[LAUNCHER_PATH + 64];
    const char *argv[5];

    if (!g_source[0]) {
        snprintf(g_rel_note, sizeof g_rel_note,
                 "Choose the disc image or the game's folder first.");
        return;
    }
#if defined(__APPLE__)
    if (release_translocated_error())
        return;
#endif
#ifdef _WIN32
    snprintf(exe, sizeof exe, "%s\\bin\\xboxrecomp-build.exe", g_release_dir);
#else
    snprintf(exe, sizeof exe, "%s/bin/xboxrecomp-build", g_release_dir);
#endif
    g_rel_relinking = g_rel_moved;
    argv[0] = exe; argv[1] = g_rel_relinking ? "relink" : "build";
    argv[2] = "--source"; argv[3] = g_source;
    argv[4] = NULL;
    g_rel_error[0] = g_rel_note[0] = '\0';
    g_rel_unsupported = g_build_cancelled = 0;
    g_build_progress = 0.0;
    snprintf(g_build_label, sizeof g_build_label, "Starting");
    g_build_detail[0] = '\0';
    g_build_started = lhost_ticks();
    if (!lhost_job_start(argv)) {
        snprintf(g_rel_error, sizeof g_rel_error,
                 "The builder could not be started (%s).", exe);
        return;
    }
    g_rel = REL_BUILDING;
}

/* One line of the builder's progress (tools/builder: one JSON object a line). */
static void release_line(const char *line)
{
    char ev[24];

    if (!json_str(line, "event", ev, sizeof ev))
        return;
    if (strcmp(ev, "progress") == 0) {
        g_build_progress = json_num(line, "overall");
        json_str(line, "label", g_build_label, sizeof g_build_label);
        if (!json_str(line, "detail", g_build_detail, sizeof g_build_detail))
            g_build_detail[0] = '\0';
    } else if (strcmp(ev, "error") == 0) {
        json_str(line, "message", g_rel_error, sizeof g_rel_error);
        g_rel_unsupported = strstr(line, "\"unsupported\":true") != NULL;
        /* Another copy of the game: relinking can't help, building can. */
        if (strstr(line, "\"rebuild\":true"))
            g_rel_moved = 0;
    }
}

static void release_tick(void)
{
    char line[4096];
    int n = 0, code;

    while (n++ < 64 && lhost_job_line(line, sizeof line))
        release_line(line);
    code = lhost_job_status();
    if (code < 0)
        return;
    if (code == 0 && !g_rel_error[0]) {
        /* Built: the game's own files now name it, and the settings are
         * its; then the ordinary launcher, Play and all. */
        g_rel_stale = 0;
        read_title();
        settings_load();
        build_rows();
        rows_for_tab();
        release_status();
        if (g_rel != REL_READY) {
            snprintf(g_rel_error, sizeof g_rel_error,
                     "The build finished but the game is not where it should be (%s).",
                     g_user_dir);
            g_rel = REL_SETUP;
            return;
        }
        /* Say so, rather than swapping screens under the player. */
        g_build_ms = lhost_ticks() - g_build_started;
        g_rel = REL_DONE;
        return;
    }
    g_rel = REL_SETUP;
    if (g_build_cancelled) {
        snprintf(g_rel_note, sizeof g_rel_note, g_rel_relinking
                 ? "Cancelled. Choose the game's files to try again."
                 : "Cancelled. Build again to start over.");
        g_rel_error[0] = '\0';
    } else if (!g_rel_error[0]) {
        snprintf(g_rel_error, sizeof g_rel_error,
                 "The build stopped (exit %d). Its log is %s/build.log.", code, g_user_dir);
    }
}

static void draw_setup(void)
{
    ThemeRect p, r;
    int i;

    p.x = 60; p.y = SETUP_DESC_Y; p.w = g_cw - 120; p.h = SETUP_DESC_H;
    theme_panel(p, 0.2);
    r.x = p.x + 24; r.y = p.y + 18; r.w = p.w - 48; r.h = 26;
    theme_text(r, g_rel_moved ? "The game's files have moved"
                  : g_rel_stale ? "Build the game again" : "Your copy of the game",
               15, 700, THEME_TEXT, THEME_LEFT);
    r.y += 36; r.h = 80;
    theme_text_wrapped(r, g_rel_moved
        ? "The game is built, but the folder it was built from is no longer where "
          "it was. Choose where it is now, or the disc image: the game is linked to "
          "it again in a few seconds, with nothing rebuilt. Your saves stay."
        : g_rel_stale
        ? "This release is newer than the game it built for you. Build it again "
          "from the same disc to bring it up to date; your saves and settings stay."
        : "Drop your disc image (.iso) or the folder the game's files are in onto "
          "this window, or choose it below. The game is built from it once, here on "
          "this computer, which takes a minute or two. An image is extracted to your "
          "home folder; a folder is linked, never copied or changed.", 12, THEME_TEXT_DIM);

    r = setup_rect(0);
    theme_panel(r, g_setup_sel == 0 ? 0.8 : 0.25);
    r.x += 18; r.w -= 36;
    if (g_source[0]) {
        char shown[LAUNCHER_PATH + 4];

        snprintf(shown, sizeof shown, "%s%s", g_source,
                 g_setup_sel == 0 && ((int)(g_pulse * 4) & 1) ? "_" : "");
        theme_text(r, shown, 12, 400, THEME_TEXT, THEME_LEFT);
    } else {
        theme_text(r, "Drop the disc image or folder here, or type or paste its path", 12, 400,
                   THEME_TEXT_DIM, THEME_LEFT);
    }
    for (i = 1; i <= 3; i++) {
        static const char *const k_labels[] = { "", "DISC IMAGE...", "FOLDER...", "BUILD" };
        const char *label = (i == 3 && g_rel_moved) ? "LINK AGAIN"
                          : (i == 3 && g_rel_stale) ? "BUILD AGAIN" : k_labels[i];

        r = setup_rect(i);
        theme_panel(r, g_setup_sel == i ? 0.9 : 0.3);
        theme_text(r, label, 12, 700,
                   (i == 3 && !g_source[0]) ? THEME_TEXT_DIM : THEME_TEXT, THEME_CENTRE);
    }

    r.x = 60; r.y = SETUP_LOW_Y; r.w = g_cw - 120; r.h = SETUP_LOW_H;
    if (g_rel_error[0]) {
        theme_panel(r, 0.15);
        r.x += 24; r.y += 16; r.w -= 48; r.h = 24;
        theme_text(r, g_rel_unsupported ? "This disc can't be used"
                      : g_rel_relinking ? "The game's files were not linked"
                      : "The build did not finish",
                   13, 700, THEME_GREEN, THEME_LEFT);
        r.y += 30; r.h = 230;
        theme_text_wrapped(r, g_rel_error, 11, THEME_TEXT);
    } else if (g_rel_note[0]) {
        r.h = 40;
        theme_text_wrapped(r, g_rel_note, 12, THEME_TEXT_DIM);
    } else {
        /* The drop target: the whole window takes a drop, but this is where
         * the eye goes to see that it does. */
        ThemeRect t;

        /* Breathing slowly with the background (g_pulse, ~2.8 s a cycle). */
        theme_panel(r, 0.12 + 0.10 * (g_pulse < 0.5 ? g_pulse * 2.0 : (1.0 - g_pulse) * 2.0));
        t = r;
        t.y = r.y + r.h / 2 - 44; t.h = 34;
        theme_text(t, "Drop the game here", 20, 700, THEME_TEXT, THEME_CENTRE);
        t.y += 40; t.h = 22;
        theme_text(t, "a disc image (.iso, .xiso), or the folder with default.xbe in it",
                   12, 400, THEME_TEXT_DIM, THEME_CENTRE);
        t.y += 26;
        theme_text(t, g_title_name, 12, 700, THEME_GREEN, THEME_CENTRE);
    }

    r.x = 60; r.y = g_ch - 44; r.w = g_cw - 120; r.h = 24;
    theme_text(r, g_pad_seen
                  ? "A  Choose      B  Quit      D-pad  Move"
                  : "Enter  Choose      Esc  Quit      Drop it on the window, or type or paste its path",
               11, 400, THEME_TEXT_DIM, THEME_LEFT);
}

static void draw_building(void)
{
    ThemeRect p, r, b;
    char pct[16];

    p.x = 60; p.y = SETUP_PANEL_Y; p.w = g_cw - 120; p.h = 300;
    theme_panel(p, 0.3);
    r.x = p.x + 30; r.y = p.y + 26; r.w = p.w - 60; r.h = 28;
    theme_text(r, g_rel_relinking ? "Finding the game's files" : "Building the game",
               16, 700, THEME_TEXT, THEME_LEFT);
    r.y += 50; r.h = 24;
    theme_text(r, g_build_label, 13, 700, THEME_GREEN, THEME_LEFT);
    snprintf(pct, sizeof pct, "%d%%", (int)(g_build_progress * 100.0 + 0.5));
    theme_text(r, pct, 13, 700, THEME_TEXT, THEME_RIGHT);
    b.x = r.x; b.y = r.y + 40; b.w = r.w; b.h = 16;
    theme_bar(b, g_build_progress, g_pulse * 2.0);   /* a sweep every ~1.4 s */
    r.y = b.y + 34; r.h = 22;
    theme_text(r, g_build_detail, 11, 400, THEME_TEXT_DIM, THEME_LEFT);
    r.y += 44; r.h = 70;
    theme_text_wrapped(r, g_rel_relinking
                          ? "Linking the game to its files again. Nothing is rebuilt."
                          : "This happens once. Later starts go straight to the game. "
                            "It is building from your own copy, on this computer.",
                       11, THEME_TEXT_DIM);

    r.x = 60; r.y = g_ch - 44; r.w = g_cw - 260; r.h = 24;
    theme_text(r, g_pad_seen ? "B  Cancel" : "Esc  Cancel", 11, 400,
               THEME_TEXT_DIM, THEME_LEFT);
    b.w = 150; b.h = 42; b.x = g_cw - 60 - b.w; b.y = g_ch - 74;
    theme_panel(b, 0.5);
    theme_text(b, "CANCEL", 13, 700, THEME_TEXT, THEME_CENTRE);
}

static void draw_done(void)
{
    ThemeRect p, r, b;
    char text[LAUNCHER_PATH + 400];
    unsigned secs = (unsigned)((g_build_ms + 500) / 1000);

    if (g_rel_relinking)
        snprintf(text, sizeof text, "%s is linked to its files at %s again. Nothing was "
                 "rebuilt, and your saves are where they were.", g_title_name, g_source);
    else if (secs >= 60)
        snprintf(text, sizeof text, "%s was built from your copy in %u min %u s. "
                 "Next time, the launcher opens straight to the settings and Play.",
                 g_title_name, secs / 60, secs % 60);
    else
        snprintf(text, sizeof text, "%s was built from your copy in %u s. "
                 "Next time, the launcher opens straight to the settings and Play.",
                 g_title_name, secs);

    p.x = 60; p.y = SETUP_PANEL_Y; p.w = g_cw - 120; p.h = 300;
    theme_panel(p, 0.3);
    r.x = p.x + 30; r.y = p.y + 26; r.w = p.w - 60; r.h = 28;
    theme_text(r, "The game is ready", 16, 700, THEME_GREEN, THEME_LEFT);
    r.y += 50; r.h = 24;
    theme_text(r, g_rel_relinking ? "Files found" : "Build complete",
               13, 700, THEME_TEXT, THEME_LEFT);
    theme_text(r, "100%", 13, 700, THEME_TEXT, THEME_RIGHT);
    b.x = r.x; b.y = r.y + 40; b.w = r.w; b.h = 16;
    theme_bar(b, 1.0, -1.0);
    r.y = b.y + 34; r.h = 90;
    theme_text_wrapped(r, text, 12, THEME_TEXT);

    r.x = 60; r.y = g_ch - 44; r.w = g_cw - 260; r.h = 24;
    theme_text(r, g_pad_seen ? "A  OK" : "Enter  OK", 11, 400,
               THEME_TEXT_DIM, THEME_LEFT);
    b.w = 150; b.h = 42; b.x = g_cw - 60 - b.w; b.y = g_ch - 74;
    theme_panel(b, 0.9);
    theme_text(b, "OK", 13, 700, THEME_TEXT, THEME_CENTRE);
}

/* OK: on to the ordinary launcher, Play and all. */
static void done_ok(void)
{
    g_rel = REL_READY;
}

static void setup_activate(int i)
{
    if (i == 1 || i == 2) {
        if (!lhost_pick(i == 2))
            snprintf(g_rel_note, sizeof g_rel_note,
                     "No file dialog here: type or paste the path in the box.");
    } else {
        release_start_build();
    }
}

static void setup_nav(int dx, int dy, int accept, int cancel)
{
    if (g_rel == REL_DONE) {
        if (accept || cancel)
            done_ok();
        return;
    }
    if (g_rel == REL_BUILDING) {
        if (cancel && !g_build_cancelled) {
            g_build_cancelled = 1;
            lhost_job_cancel();
        }
        return;
    }
    if (dy < 0) g_setup_sel = 0;
    if (dy > 0 && g_setup_sel == 0) g_setup_sel = 1;
    if (dx && g_setup_sel > 0) {
        g_setup_sel += dx;
        if (g_setup_sel < 1) g_setup_sel = 1;
        if (g_setup_sel > 3) g_setup_sel = 3;
    }
    if (accept)
        setup_activate(g_setup_sel);
    if (cancel)
        lhost_close();
}

static void setup_click(int mx, int my)
{
    int i;

    if (g_rel == REL_DONE) {
        if (hit_play(mx, my))
            done_ok();
        return;
    }
    if (g_rel == REL_BUILDING) {
        if (hit_play(mx, my) && !g_build_cancelled) {
            g_build_cancelled = 1;
            lhost_job_cancel();
        }
        return;
    }
#ifdef LAUNCHER_SHOWCASE
    if (mx >= g_cw - 60 - 200 - 20 - 150 && mx < g_cw - 60 - 200 - 20 &&
        my >= g_ch - 68 && my < g_ch - 22) {      /* Quit, beside Build */
        lhost_close();
        return;
    }
#endif
    for (i = 0; i <= 3; i++)
        if (in_rect(setup_rect(i), mx, my)) {
            g_setup_sel = i;
            if (i)
                setup_activate(i);
        }
}

static void setup_char(unsigned ch)
{
    size_t n = strlen(g_source);

    if (g_rel != REL_SETUP)
        return;
    if (ch == 22) {
        char paste[LAUNCHER_PATH];

        if (lhost_paste(paste, sizeof paste))
            snprintf(g_source, sizeof g_source, "%s", paste);
    } else if (ch == 8) {
        if (n) g_source[n - 1] = '\0';
    } else if (ch >= 32 && ch < 127 && n + 1 < sizeof g_source) {
        g_source[n] = (char)ch;
        g_source[n + 1] = '\0';
    } else {
        return;
    }
    g_setup_sel = 0;
    g_rel_note[0] = '\0';
}

void launcher_picked(const char *path)
{
    if (!path) {
        snprintf(g_rel_note, sizeof g_rel_note,
                 "Nothing chosen. If no dialog appeared, type or paste the path in the box.");
        return;
    }
    snprintf(g_source, sizeof g_source, "%s", path);
    release_start_build();
}

void launcher_dropped(const char *path)
{
    if (!path || !*path || !g_release || g_rel != REL_SETUP)
        return;
    g_setup_sel = 3;
    g_rel_note[0] = '\0';
    launcher_picked(path);
}

/* The rows of the tab that is open: the Video and System Link settings, the
 * Input bindings, or About. The plain launcher draws them under its tabs;
 * the showcase inside a panel. */
static void draw_tab_body(void)
{
    ThemeRect r;

    if (g_tab == TAB_VIDEO) {
        draw_rows(g_video_rows, g_video_count, 0);
#ifdef LAUNCHER_GAMES
    } else if (g_tab == TAB_ADVANCED) {
        draw_rows(g_adv_rows, g_adv_count, 0);
#endif
    } else if (g_tab == TAB_LINK) {
        draw_link();
    } else if (g_tab == TAB_INPUT) {
        BindPort *bp = &g_bind.port[g_bind_port];
        char line[160];
        int i;

#ifdef LAUNCHER_SHOWCASE
        sc_draw_input();
        (void)bp; (void)line; (void)i; (void)r;
        return;
#endif

        /* Column headings, so the two sides are not a guess. */
        {
            ThemeRect h2 = row_rect(0);

            h2.y -= 24; h2.h = 20;
            h2.x += 300; h2.w = 200;
            theme_text(h2, "CONTROLLER", 10, 700,
                       g_bind_col == 0 ? THEME_GREEN : THEME_TEXT_DIM, THEME_LEFT);
            h2.x += 210;
            theme_text(h2, "KEYBOARD / MOUSE", 10, 700,
                       g_bind_col == 1 ? THEME_GREEN : THEME_TEXT_DIM, THEME_LEFT);
        }

        for (i = 0; i < BIND_ROWS_VISIBLE; i++) {
            int k = g_bind_top + i;
            ThemeRect rr, lr, cv;
            double lit;
            const char *label = NULL;

            if (k >= BIND_TOTAL_ROWS)
                break;
            rr = row_rect(i);
            rr.h = g_row_pitch - 4 < 46 ? g_row_pitch - 4 : 46;
            lit = (i == g_sel) ? 1.0 : 0.0;
            theme_panel(rr, lit);

            lr = rr; lr.x += 22; lr.w = 270;
            cv = rr; cv.x += 300; cv.w = 400;

            if (k == BIND_ROW_PORT) {
                snprintf(line, sizeof line, "Controller %d", g_bind_port + 1);
                theme_text(lr, "Editing", 12, 600,
                           lit > 0.5 ? THEME_TEXT : THEME_TEXT_DIM, THEME_LEFT);
                theme_text(cv, line, 12, 400,
                           lit > 0.5 ? THEME_GREEN : THEME_TEXT_DIM, THEME_LEFT);
            } else if (k == BIND_ROW_DEVICE) {
                if (bp->device == BIND_DEV_PAD) {
                    char name[64];

                    recomp_pad_name(bp->pad, name, sizeof name);
                    if (name[0])
                        snprintf(line, sizeof line, "Gamepad %d  (%s)", bp->pad + 1, name);
                    else
                        snprintf(line, sizeof line, "Gamepad %d  (not plugged in)", bp->pad + 1);
                } else if (bp->device == BIND_DEV_KEYBOARD) {
                    snprintf(line, sizeof line, "Keyboard");
                } else {
                    snprintf(line, sizeof line, "Nothing");
                }
                theme_text(lr, "Read from", 12, 600,
                           lit > 0.5 ? THEME_TEXT : THEME_TEXT_DIM, THEME_LEFT);
                theme_text(cv, line, 12, 400,
                           lit > 0.5 ? THEME_GREEN : THEME_TEXT_DIM, THEME_LEFT);
            } else if (k == BIND_ROW_API) {
                theme_text(lr, "Controllers", 12, 600,
                           lit > 0.5 ? THEME_TEXT : THEME_TEXT_DIM, THEME_LEFT);
                theme_text(cv, g_bind.pad_api == BIND_PAD_API_XINPUT
                                   ? "Xbox controllers only (XInput)"
                                   : "All controllers (SDL3)",
                           12, 400, lit > 0.5 ? THEME_GREEN : THEME_TEXT_DIM, THEME_LEFT);
            } else if (k == BIND_ROW_MOUSE) {
                theme_text(lr, "Mouse look", 12, 600,
                           lit > 0.5 ? THEME_TEXT : THEME_TEXT_DIM, THEME_LEFT);
                theme_text(cv, g_settings.mouse_look
                                   ? "On  (the mouse moves controller 1's right stick)"
                                   : "Off",
                           12, 400, lit > 0.5 ? THEME_GREEN : THEME_TEXT_DIM, THEME_LEFT);
            } else if (k == BIND_ROW_SENS) {
                snprintf(line, sizeof line, "%d%s", g_settings.mouse_sensitivity,
                         g_settings.mouse_sensitivity == RECOMP_MOUSE_SENSITIVITY_DEFAULT
                             ? "  (default)" : "");
                theme_text(lr, "Mouse sensitivity", 12, 600,
                           lit > 0.5 ? THEME_TEXT : THEME_TEXT_DIM, THEME_LEFT);
                theme_text(cv, line, 12, 400,
                           lit > 0.5 ? THEME_GREEN : THEME_TEXT_DIM, THEME_LEFT);
            } else if (k == BIND_ROW_RESET) {
                theme_text(lr, "Reset this controller", 12, 600,
                           lit > 0.5 ? THEME_TEXT : THEME_TEXT_DIM, THEME_LEFT);
                theme_text(cv, "Back to the defaults", 12, 400,
                           lit > 0.5 ? THEME_GREEN : THEME_TEXT_DIM, THEME_LEFT);
            } else {
                int c = k - BIND_HEAD_ROWS;

                label = bind_control_labels[c];
                theme_text(lr, label, 12, 600,
                           lit > 0.5 ? THEME_TEXT : THEME_TEXT_DIM, THEME_LEFT);

                cv.w = 200;
                theme_text(cv,
                           (g_capturing && lit > 0.5 && g_bind_col == 0)
                               ? "press something..." : bind_source_label(bp->pad_src[c]),
                           12, 400,
                           (lit > 0.5 && g_bind_col == 0) ? THEME_GREEN : THEME_TEXT_DIM,
                           THEME_LEFT);
                cv.x += 210;
                theme_text(cv,
                           (g_capturing && lit > 0.5 && g_bind_col == 1)
                               ? "press a key or click..." : bind_source_label(bp->key_src[c]),
                           12, 400,
                           (lit > 0.5 && g_bind_col == 1) ? THEME_GREEN : THEME_TEXT_DIM,
                           THEME_LEFT);
            }

            if (lit > 0.5 && k == BIND_ROW_SENS)
                theme_arrows(arrows_rect(rr),
                             g_settings.mouse_sensitivity > RECOMP_MOUSE_SENSITIVITY_MIN,
                             g_settings.mouse_sensitivity < RECOMP_MOUSE_SENSITIVITY_MAX, lit);
            else if (lit > 0.5 && k < BIND_ROW_RESET)
                theme_arrows(arrows_rect(rr), 1, 1, lit);
        }

        /* Where we are in a list longer than the screen. */
        {
            ThemeRect sb;

            sb.x = g_row_x + g_row_w + 12;
            sb.w = 4;
            sb.h = (BIND_ROWS_VISIBLE * g_row_pitch) * BIND_ROWS_VISIBLE / BIND_TOTAL_ROWS;
            sb.y = row_rect(0).y +
                   (BIND_ROWS_VISIBLE * g_row_pitch - sb.h) * g_bind_top /
                   (BIND_TOTAL_ROWS - BIND_ROWS_VISIBLE);
            theme_panel(sb, 0.5);
        }

        r.x = g_row_x + 2; r.y = row_rect(0).y + BIND_ROWS_VISIBLE * g_row_pitch + 2;
        r.w = g_row_w - 4; r.h = 40;
        {
            int k = g_bind_top + g_sel;

            theme_text_wrapped(r,
                g_capturing ? (g_bind_col == 1
                                   ? "Press a key, or click any mouse button. Escape cancels."
                                   : "Press what you want this to be. Escape cancels.")
                : k == BIND_ROW_PORT   ? "Which of the four controllers these bindings are for."
                : k == BIND_ROW_DEVICE ? "What this controller reads: a gamepad, the keyboard, or nothing."
                : k == BIND_ROW_API    ? "All controllers reads Xbox, PlayStation, Switch and most other pads. "
                                         "Xbox controllers only is the older XInput path, for a pad that misbehaves. "
                                         "Every game uses this."
                : k == BIND_ROW_MOUSE  ? "Moving the mouse turns controller 1's right stick, and the stick "
                                         "itself still works. Click in the game to give it the pointer; "
                                         "switching away gives it back. This game only."
                : k == BIND_ROW_SENS   ? "How far a movement of the mouse pushes the stick: higher turns faster. "
                                         "A or Enter goes back to the default. This game only."
                : k == BIND_ROW_RESET  ? "Put this controller back to the built-in mapping."
                : "Left and right choose the controller or the keyboard and mouse column. "
                  "A or Enter rebinds. Bindings are shared by every game.",
                11, THEME_TEXT_DIM);
        }
    } else {
        ThemeRect p = row_rect(0);
        char line[1024];

        p.h = 190;
        theme_panel(p, 0.25);
        p.x += 24; p.y += 18; p.w -= 48; p.h = 26;
        theme_text(p, g_title_name, 15, 700, THEME_TEXT, THEME_LEFT);

        p.y += 32;
        snprintf(line, sizeof line, "Title id  %08X", g_title_id);
        theme_text(p, line, 11, 400, THEME_TEXT_DIM, THEME_LEFT);

        p.y += 24;
        {
            char path[1024];
            if (recomp_settings_path(g_title_id, path, sizeof path))
                snprintf(line, sizeof line, "Settings  %s", path);
            else
                snprintf(line, sizeof line, "Settings  (nowhere to write)");
        }
        theme_text(p, line, 11, 400, THEME_TEXT_DIM, THEME_LEFT);

        p.y += 24;
        if (g_release)
            snprintf(line, sizeof line, "Game      %s/%s (built from %s)",
                     g_user_dir, g_release_exe, g_source[0] ? g_source : "your disc");
        else
        {
            char name[160];
            game_exe_name(name, sizeof name);
            snprintf(line, sizeof line, "Game      %s", name);
        }
        theme_text(p, line, 11, 400, THEME_TEXT_DIM, THEME_LEFT);

        /* Where the title id came from, or that it did not: without it the
         * settings above go to default.conf, which the game does not read. */
        p.y += 24;
        if (g_xbe_found[0])
            snprintf(line, sizeof line, "Files     %s", g_xbe_found);
        else
            snprintf(line, sizeof line, "Files     not found -- settings will not reach the game");
        theme_text(p, line, 11, 400, g_xbe_found[0] ? THEME_TEXT_DIM : THEME_TEXT,
                   THEME_LEFT);

        p.y += 34; p.h = 60;
        theme_text_wrapped(p,
            "A native build of an Xbox game, not an emulator. Settings "
            "chosen here are written to a file the game reads when it starts.",
            11, THEME_TEXT_DIM);
    }
    (void)r;
}

#if defined(LAUNCHER_HERO)
#include "launcher_hero.inc"
#elif defined(LAUNCHER_SHOWCASE)
#include "launcher_showcase.inc"
#endif

/* ------------------------------------------ the session list ("Find a Game")
 *
 * Through an online server, a host's Listing: Public lists its session on the
 * server when it plays (with a name and a password's hash), and a joiner's
 * Find a Game shows the server's public sessions and fills in the code of the
 * one picked, asking the password first when it has one (net_session.h). The
 * same rows and words as the Mac launcher's (timeslip mac/ts2_launcher.m).
 * The server is asked on a thread of its own; its answer is taken up by
 * dlg_tick, and a dialog over the window shows what there is to choose. */

typedef enum { DLG_NONE, DLG_BUSY, DLG_LIST, DLG_PASS_SET, DLG_PASS_JOIN, DLG_UNLISTED } DlgKind;
enum { JOB_LIST = 1, JOB_REVEAL, JOB_ANNOUNCE };
#define DLG_ROOMS   12                  /* a list fits one datagram: never more than this */
#define DLG_SHOWN   6                   /* rooms shown at once */
#define DLG_ELL     "\xe2\x80\xa6"       /* an ellipsis */

static DlgKind        g_dlg;
static int            g_dlg_btn;        /* the focused button */
static int            g_dlg_hot = -1;   /* the button under the pointer */
static int            g_dlg_pick;       /* the room chosen */
static int            g_dlg_top;        /* the first room shown */
static char           g_dlg_text[64];   /* a password being typed (never kept) */
static char           g_dlg_note[320];  /* what went wrong, over the list */
static char           g_dlg_busy[200];
static char           g_dlg_addr[128];  /* the server asked */
static NetSessionRoom g_rooms[DLG_ROOMS];
static int            g_room_count, g_rooms_ok;

/* The job on its thread: what it was given, what came back. */
static volatile long  g_job_state;      /* 0 none, 1 asking, 2 answered */
static int            g_job_kind, g_job_mode, g_job_ok;
static char           g_job_addr[128], g_job_code[80], g_job_name[136], g_job_hash[24], g_job_id[8];
static char           g_job_err[320], g_job_answer[80];
static NetSessionRoom g_job_rooms[DLG_ROOMS];
static int            g_job_count;

static int dlg_open(void) { return g_dlg != DLG_NONE; }

static void job_thread(void)
{
    if (g_job_kind == JOB_LIST)
        g_job_ok = net_session_list(g_job_addr, g_job_mode, g_job_rooms, DLG_ROOMS, &g_job_count,
                                    g_job_err, sizeof g_job_err);
    else if (g_job_kind == JOB_REVEAL)
        g_job_ok = net_session_reveal(g_job_addr, g_job_id, g_job_hash, g_job_answer, sizeof g_job_answer,
                                      g_job_err, sizeof g_job_err);
    else
        g_job_ok = net_session_announce(g_job_addr, g_job_mode, g_job_code, g_job_name, g_job_hash,
                                        g_job_err, sizeof g_job_err);
    lhost_publish(&g_job_state, 2);
}

/* Ask the server on a thread; the dialog says so until dlg_tick has the answer. */
static void job_start(int kind, const char *busy)
{
    if (lhost_read(&g_job_state) == 1)
        return;                          /* one at a time */
    g_job_kind = kind;
    g_job_mode = LINK_COOP(g_link_mode) ? NET_SESSION_COOP : NET_SESSION_SYSLINK;
    snprintf(g_job_addr, sizeof g_job_addr, "%s", g_dlg_addr);
    g_job_err[0] = g_job_answer[0] = 0;
    snprintf(g_dlg_busy, sizeof g_dlg_busy, "%s", busy);
    g_dlg = DLG_BUSY;
    lhost_publish(&g_job_state, 1);
    if (!lhost_thread(job_thread)) {
        g_job_ok = 0;
        snprintf(g_job_err, sizeof g_job_err, "Can't reach the server.");
        lhost_publish(&g_job_state, 2);
    }
}

static void dlg_close(void)
{
    g_dlg = DLG_NONE;
    g_dlg_hot = -1;
    memset(g_dlg_text, 0, sizeof g_dlg_text);
}

static void find_look(void)
{
    char busy[200];

    snprintf(busy, sizeof busy, "Asking %s for its public sessions" DLG_ELL, g_dlg_addr);
    job_start(JOB_LIST, busy);
}

/* The answer, on the UI thread. */
static void dlg_tick(void)
{
    if (lhost_read(&g_job_state) != 2)
        return;
    lhost_publish(&g_job_state, 0);
    if (g_dlg == DLG_NONE)
        return;                          /* cancelled while it asked */
    if (g_job_kind == JOB_LIST) {
        g_rooms_ok = g_job_ok;
        g_room_count = g_job_ok ? g_job_count : 0;
        memcpy(g_rooms, g_job_rooms, sizeof g_rooms);
        if (!g_job_ok)
            snprintf(g_dlg_note, sizeof g_dlg_note, "%s", g_job_err[0] ? g_job_err : "The server didn't answer.");
        g_dlg_pick = g_dlg_top = 0;
        g_dlg_btn = 0;
        g_dlg = DLG_LIST;
    } else if (g_job_kind == JOB_REVEAL) {
        if (g_job_ok) {
            snprintf(g_settings.syslink_code, sizeof g_settings.syslink_code, "%s", g_job_answer);
            settings_save();
            link_rows_changed();
            dlg_close();
        } else {                         /* the server's words, then the list again */
            snprintf(g_dlg_note, sizeof g_dlg_note, "%s", g_job_err[0] ? g_job_err : "The server didn't answer.");
            find_look();
        }
    } else {
        if (g_job_ok) {
            dlg_close();
            do_play_now(1);
        } else {
            snprintf(g_dlg_note, sizeof g_dlg_note, "%s\n\nFriends can still join with the session code.",
                     g_job_err[0] ? g_job_err : "The server didn't answer.");
            g_dlg_btn = 0;
            g_dlg = DLG_UNLISTED;
        }
    }
}

/* Find a Game, Password or Start Game, pressed. */
static void link_action(int action)
{
    if (action == ACT_START_GAME) {
        start_together();
        return;
    }
    if (action == ACT_PASSWORD) {
        memset(g_dlg_text, 0, sizeof g_dlg_text);
        g_dlg_btn = 0;
        g_dlg = DLG_PASS_SET;
        return;
    }
    if (action != ACT_FIND_GAME)
        return;
    if (!g_settings.online_server[0]) {  /* the server first: its row */
        int i;

        for (i = 0; i < g_link_count; i++)
            if (g_link_rows[i].text == g_settings.online_server)
                g_sel = i;
        return;
    }
    snprintf(g_dlg_addr, sizeof g_dlg_addr, "%s", g_settings.online_server);
    g_dlg_note[0] = 0;
    find_look();
}

/* Play as a public host through a server: listed first (1: asking now). */
static int play_announces(void)
{
    char busy[200];

    if (!LINK_VIA_SERVER || !LINK_HOSTS(g_link_mode) || g_link_listing != 1 ||
        !g_settings.online_server[0] || strlen(g_settings.syslink_code) < 4)
        return 0;
    settings_save();
    snprintf(g_dlg_addr, sizeof g_dlg_addr, "%s", g_settings.online_server);
    snprintf(g_job_code, sizeof g_job_code, "%s", g_settings.syslink_code);
    snprintf(g_job_name, sizeof g_job_name, "%s",
             g_settings.online_name[0] ? g_settings.online_name : LAUNCHER_SESSION_NAME);
    snprintf(g_job_hash, sizeof g_job_hash, "%s", g_settings.online_pass_hash);
    snprintf(busy, sizeof busy, "Listing your session on %s" DLG_ELL, g_dlg_addr);
    job_start(JOB_ANNOUNCE, busy);
    return 1;
}

/* ---- what each dialog shows ---- */

static const char *dlg_title(void)
{
    switch (g_dlg) {
    case DLG_PASS_SET:
    case DLG_PASS_JOIN: return "Password";
    case DLG_UNLISTED:  return "Your session isn't listed";
    case DLG_BUSY:      return g_job_kind == JOB_ANNOUNCE ? "Listing your session" : "Find a Game";
    default:            return "Find a Game";
    }
}

/* Its buttons, left to right; how many. */
static int dlg_buttons(const char **b)
{
    switch (g_dlg) {
    case DLG_LIST:
        if (g_room_count) {
            b[0] = "Join"; b[1] = "Look Again"; b[2] = "Cancel";
            return 3;
        }
        b[0] = "Look Again"; b[1] = "Cancel";
        return 2;
    case DLG_PASS_SET:  b[0] = "OK";   b[1] = "Cancel"; return 2;
    case DLG_PASS_JOIN: b[0] = "Join"; b[1] = "Cancel"; return 2;
    case DLG_UNLISTED:  b[0] = "Play"; b[1] = "Cancel"; return 2;
    default:            b[0] = "Cancel";                return 1;
    }
}

static void dlg_info(char *out, size_t n)
{
    const char *kind = LINK_COOP(g_link_mode) ? "co-op sessions" : "System Link sessions";

    switch (g_dlg) {
    case DLG_LIST:
        if (!g_rooms_ok)
            snprintf(out, n, "%s", g_dlg_note);
        else if (!g_room_count)
            snprintf(out, n, "%s%sNo public %s on %s right now. A host sets Listing to Public; or type the"
                     " code a friend gave you.", g_dlg_note, g_dlg_note[0] ? "\n\n" : "", kind, g_dlg_addr);
        else
            snprintf(out, n, "%s%sPublic sessions on %s:", g_dlg_note, g_dlg_note[0] ? "\n\n" : "", g_dlg_addr);
        break;
    case DLG_PASS_SET:
        snprintf(out, n, "Friends type this to join your session through Find a Game. Leave it empty for"
                 " none. Only a scrambled form of it is kept, here and at the server.");
        break;
    case DLG_PASS_JOIN:
        snprintf(out, n, "%s has a password. The host can tell you it.", g_rooms[g_dlg_pick].name);
        break;
    case DLG_UNLISTED:
        snprintf(out, n, "%s", g_dlg_note);
        break;
    default:
        snprintf(out, n, "%s", g_dlg_busy);
        break;
    }
}

static int dlg_has_field(void) { return g_dlg == DLG_PASS_SET || g_dlg == DLG_PASS_JOIN; }
static int dlg_rows(void)
{
    int n = g_dlg == DLG_LIST ? g_room_count : 0;
    return n > DLG_SHOWN ? DLG_SHOWN : n;
}

/* Where everything goes: the box, the text, the rooms, the field, the buttons. */
typedef struct { ThemeRect box, title, info, rows, field, btn[3]; int nbtn; } DlgLayout;

static DlgLayout dlg_layout(void)
{
    DlgLayout L;
    const char *b[3];
    int w = g_cw - 160 < 640 ? g_cw - 160 : 640, h, i, bw = 150, x, info_h;

    memset(&L, 0, sizeof L);
    L.nbtn = dlg_buttons(b);
    info_h = g_dlg == DLG_UNLISTED || (g_dlg == DLG_LIST && g_dlg_note[0]) ? 96 : 56;
    h = 24 + 30 + 10 + info_h + 12 + dlg_rows() * 36 + (dlg_has_field() ? 50 : 0) + 20 + 44 + 24;
    L.box.w = w; L.box.h = h;
    L.box.x = (g_cw - w) / 2; L.box.y = (g_ch - h) / 2;
    L.title = L.box; L.title.x += 28; L.title.w -= 56; L.title.y += 24; L.title.h = 30;
    L.info = L.title; L.info.y += 40; L.info.h = info_h;
    L.rows = L.info; L.rows.y += info_h + 12; L.rows.h = dlg_rows() * 36;
    L.field = L.rows; L.field.y += L.rows.h; L.field.h = dlg_has_field() ? 38 : 0;
    x = L.box.x + L.box.w - 28;
    for (i = L.nbtn - 1; i >= 0; i--) {
        x -= bw;
        L.btn[i].x = x; L.btn[i].w = bw;
        L.btn[i].y = L.box.y + L.box.h - 24 - 44; L.btn[i].h = 44;
        x -= 16;
    }
    return L;
}

static void dlg_room_line(const NetSessionRoom *r, char *out, size_t n)
{
    snprintf(out, n, "%s \xc2\xb7 %d of %d players%s", r->name, r->players, r->places,
             r->locked ? " \xc2\xb7 password" : "");
}

static void dlg_draw(void)
{
    DlgLayout L = dlg_layout();
    const char *b[3];
    char info[700], line[200];
    int i;
    ThemeRect all;

    dlg_buttons(b);
    all.x = 0; all.y = 0; all.w = g_cw; all.h = g_ch;
    theme_fill(all, THEME_INK_RGB_OR_BG, 0.6);
#ifdef LAUNCHER_SHOWCASE
    sc_box(L.box, 0.95, 1);
#else
    theme_panel(L.box, 0.3);
#endif
    theme_text_ex(L.title, dlg_title(), 16, 700, THEME_TEXT, THEME_LEFT, 0, THEME_FACE_BODY, 0);
    dlg_info(info, sizeof info);
    theme_text_wrapped(L.info, info, 12, g_dlg == DLG_LIST && !g_rooms_ok ? THEME_TEXT : THEME_TEXT_DIM);
    for (i = 0; i < dlg_rows(); i++) {
        int k = g_dlg_top + i;
        ThemeRect r = L.rows;

        r.y += i * 36; r.h = 32;
        if (k == g_dlg_pick) {
            theme_fill(r, THEME_ACCENT_RGB, 0.18);
            theme_outline(r, THEME_ACCENT_RGB, 0.9, 1);
        }
        r.x += 12; r.w -= 24;
        dlg_room_line(&g_rooms[k], line, sizeof line);
        theme_text_ex(r, line, 13, k == g_dlg_pick ? 600 : 400, k == g_dlg_pick ? THEME_TEXT : THEME_TEXT_DIM,
                      THEME_LEFT, 0, THEME_FACE_BODY, 0);
    }
    if (dlg_has_field()) {
        ThemeRect f = L.field;
        size_t n = strlen(g_dlg_text), k;

        f.h = 32;
        theme_fill(f, THEME_INK_RGB_OR_BG, 0.9);
        theme_outline(f, THEME_ACCENT_RGB, 0.9, 1);
        line[0] = 0;
        for (k = 0; k < n && k < 60; k++)
            strcat(line, "\xe2\x80\xa2");          /* a dot a letter: never the password */
        if ((int)(g_pulse * 6.0) % 2 == 0)
            strcat(line, "_");
        f.x += 12; f.w -= 24;
        theme_text_ex(f, line, 13, 400, THEME_TEXT, THEME_LEFT, 0, THEME_FACE_BODY, 0);
    }
    for (i = 0; i < L.nbtn; i++) {
#ifdef LAUNCHER_SHOWCASE
        sc_button_ex(L.btn[i], b[i], i == 0 && g_dlg != DLG_BUSY, i == g_dlg_btn || i == g_dlg_hot, 0, 0);
#else
        theme_panel(L.btn[i], i == g_dlg_btn || i == g_dlg_hot ? 1.0 : 0.3);
        theme_text_ex(L.btn[i], b[i], 13, 700, i == g_dlg_btn ? THEME_GREEN : THEME_TEXT, THEME_CENTRE, 0,
                      THEME_FACE_BODY, 0);
#endif
    }
}

/* ---- what the player does ---- */

static void dlg_press(int btn)
{
    const char *b[3];
    const char *what;
    char hash[NET_SESSION_HASH_LEN + 1];

    if (btn < 0 || btn >= dlg_buttons(b))
        return;
    what = b[btn];
    if (!strcmp(what, "Cancel")) {
        dlg_close();
    } else if (!strcmp(what, "Look Again")) {
        g_dlg_note[0] = 0;
        find_look();
    } else if (!strcmp(what, "OK")) {          /* the password set: its hash, or none */
        if (g_dlg_text[0])
            net_session_hash(g_dlg_text, g_settings.online_pass_hash);
        else
            g_settings.online_pass_hash[0] = 0;
        settings_save();
        dlg_close();
    } else if (!strcmp(what, "Play")) {
        dlg_close();
        do_play_now(1);
    } else if (!strcmp(what, "Join")) {
        if (g_dlg == DLG_LIST && g_rooms[g_dlg_pick].locked) {
            memset(g_dlg_text, 0, sizeof g_dlg_text);
            g_dlg_btn = 0;
            g_dlg = DLG_PASS_JOIN;
            return;
        }
        hash[0] = 0;
        if (g_dlg == DLG_PASS_JOIN)
            net_session_hash(g_dlg_text, hash);
        memset(g_dlg_text, 0, sizeof g_dlg_text);
        snprintf(g_job_id, sizeof g_job_id, "%s", g_rooms[g_dlg_pick].id);
        snprintf(g_job_hash, sizeof g_job_hash, "%s", hash);
        g_dlg_note[0] = 0;
        job_start(JOB_REVEAL, "Asking for the session's code" DLG_ELL);
    }
}

static void dlg_nav(int dx, int dy, int accept, int cancel)
{
    const char *b[3];
    int n = dlg_buttons(b);

    if (cancel) {
        dlg_press(n - 1);                     /* the last is always Cancel */
        return;
    }
    if (dy && g_dlg == DLG_LIST && g_room_count) {
        g_dlg_pick += dy;
        if (g_dlg_pick < 0) g_dlg_pick = 0;
        if (g_dlg_pick >= g_room_count) g_dlg_pick = g_room_count - 1;
        if (g_dlg_pick < g_dlg_top) g_dlg_top = g_dlg_pick;
        if (g_dlg_pick >= g_dlg_top + DLG_SHOWN) g_dlg_top = g_dlg_pick - DLG_SHOWN + 1;
    }
    if (dx) {
        g_dlg_btn += dx;
        if (g_dlg_btn < 0) g_dlg_btn = 0;
        if (g_dlg_btn >= n) g_dlg_btn = n - 1;
    }
    if (accept)
        dlg_press(g_dlg_btn);
}

static void dlg_char(unsigned ch)
{
    size_t len = strlen(g_dlg_text);

    if (!dlg_has_field())
        return;
    if (ch == 8) {
        if (len)
            g_dlg_text[len - 1] = 0;
    } else if (ch == 22) {                      /* paste: its first line */
        char text[128];
        const char *s;

        if (lhost_paste(text, sizeof text))
            for (s = text; *s && *s != '\r' && *s != '\n'; s++)
                dlg_char((unsigned char)*s);
    } else if (ch >= 32 && ch < 127 && len + 1 < sizeof g_dlg_text) {
        g_dlg_text[len] = (char)ch;
        g_dlg_text[len + 1] = 0;
    }
}

static int dlg_hit_button(int mx, int my)
{
    DlgLayout L = dlg_layout();
    int i;

    for (i = 0; i < L.nbtn; i++)
        if (mx >= L.btn[i].x && mx < L.btn[i].x + L.btn[i].w &&
            my >= L.btn[i].y && my < L.btn[i].y + L.btn[i].h)
            return i;
    return -1;
}

static void dlg_click(int mx, int my)
{
    DlgLayout L = dlg_layout();
    int b = dlg_hit_button(mx, my);

    if (b >= 0) {
        g_dlg_btn = b;
        dlg_press(b);
        return;
    }
    if (g_dlg == DLG_LIST && mx >= L.rows.x && mx < L.rows.x + L.rows.w &&
        my >= L.rows.y && my < L.rows.y + L.rows.h) {
        g_dlg_pick = g_dlg_top + (my - L.rows.y) / 36;
        if (g_dlg_pick >= g_room_count)
            g_dlg_pick = g_room_count - 1;
    }
}

static void dlg_hover(int mx, int my)
{
    g_dlg_hot = dlg_hit_button(mx, my);
}

static void draw(void)
{
    ThemeRect r;
    int i;

#ifdef LAUNCHER_SHOWCASE
    if (sc_draw())
        return;
#endif
    {
        /* The title's artwork behind it all, once it is there (launcher_art.c). */
        int w = 0, h = 0;
        const uint32_t *bd = launcher_art_backdrop(&w, &h);

        theme_backdrop(bd, w, h);
    }
    theme_background(g_pulse);

    /* Title: the game's clear logo when there is one, else its own name,
     * from its certificate. */
    r.x = 60; r.y = 30; r.w = g_cw - 120; r.h = 46;
    {
        int w = 0, h = 0;
        const uint32_t *logo = launcher_art_logo(&w, &h);

        if (logo) {
            ThemeRect lr = r;

            lr.y = 14; lr.h = 74; lr.w = 340;
            theme_picture(lr, logo, w, h, THEME_LEFT);
        } else {
            theme_text(r, g_title_name, 26, 700, THEME_TEXT, THEME_LEFT);
        }
    }

    /* A release without its game yet: the disc, or the build. */
    if (g_release && g_rel != REL_READY) {
        if (g_rel == REL_BUILDING)
            draw_building();
        else if (g_rel == REL_DONE)
            draw_done();
        else
            draw_setup();
        return;
    }

    for (i = 0; i < TAB_COUNT; i++) {
        ThemeRect t = tab_rect(i);

        theme_text(t, k_tab_names[i], 12, 700,
                   i == (int)g_tab ? THEME_GREEN : THEME_TEXT_DIM, THEME_CENTRE);
    }
    {
        ThemeRect a = tab_rect(g_tab_from), b = tab_rect(g_tab);

        a.y += 34; b.y += 34;
        theme_tab_underline(a, b, g_tab_t);
    }

    draw_tab_body();

    /* The footer says how to drive it, and changes with what is plugged in. */
    r.x = 60; r.y = g_ch - 44; r.w = g_cw - 260; r.h = 24;
    theme_text(r, g_pad_seen
                  ? "A  Play      B  Quit      LB RB  Change tab      D-pad  Move"
                  : "Enter  Play      Esc  Quit      Tab  Change tab      Arrows  Move",
               11, 400, THEME_TEXT_DIM, THEME_LEFT);

    {   /* Play, always on screen, always the obvious thing to press. */
        ThemeRect b;

        b.w = 150; b.h = 42;
        b.x = g_cw - 60 - b.w;
        b.y = g_ch - 74;
        theme_panel(b, 0.85);
        theme_text(b, "PLAY", 13, 700, THEME_TEXT, THEME_CENTRE);
    }
}

/* ---------------------------------------------------------------- window */

static int hit_row(int mx, int my)
{
    int i, count;

    if (!tab_rows(&count))
        return -1;
    for (i = 0; i < count; i++) {
        ThemeRect r = row_rect(i);

        if (mx >= r.x && mx < r.x + r.w && my >= r.y && my < r.y + r.h)
            return i;
    }
    return -1;
}

/* The Input tab's visible row under the mouse, or -1. Its rows are shorter
 * than the Video tab's (46, not 52) and the list scrolls. */
static int hit_bind_row(int mx, int my)
{
    int j;

    if (g_tab != TAB_INPUT)
        return -1;
    for (j = 0; j < BIND_ROWS_VISIBLE && g_bind_top + j < BIND_TOTAL_ROWS; j++) {
        ThemeRect r = row_rect(j);

        r.h = g_row_pitch - 4 < 46 ? g_row_pitch - 4 : 46;
        if (mx >= r.x && mx < r.x + r.w && my >= r.y && my < r.y + r.h)
            return j;
    }
    return -1;
}

static int hit_play(int mx, int my)
{
#ifdef LAUNCHER_SHOWCASE
    return mx >= g_cw - 60 - 200 && mx < g_cw - 60 &&
           my >= g_ch - 68 && my < g_ch - 22;
#else
    return mx >= g_cw - 60 - 150 && mx < g_cw - 60 &&
           my >= g_ch - 74 && my < g_ch - 32;
#endif
}

#ifdef LAUNCHER_GAMES
/* Where each game's program is: the first of its folders (launcher_games.h)
 * that has it, as a full path. */
static void games_find(void)
{
    char here[LAUNCHER_PATH], dir[LAUNCHER_PATH * 2], exe[LAUNCHER_PATH * 2 + 64];
    int i, j;

    if (!host_exe_path(here, sizeof here))
        return;
    host_path_dirname(here);
    for (i = 0; i < launcher_game_count && i < LAUNCHER_GAMES_MAX; i++) {
        const LauncherGame *g = &launcher_games[i];

        g_game_home[i][0] = '\0';
        for (j = 0; g->dirs && g->dirs[j]; j++) {
            FILE *f;

            if (!strcmp(g->dirs[j], "."))
                snprintf(dir, sizeof dir, "%s", here);
            else
                snprintf(dir, sizeof dir, "%s/%s", here, g->dirs[j]);
#ifdef _WIN32
            snprintf(exe, sizeof exe, "%s/%s.exe", dir, g->exe);
#else
            snprintf(exe, sizeof exe, "%s/%s", dir, g->exe);
#endif
            if ((f = fopen(exe, "rb")) != NULL) {
                fclose(f);
                lhost_full_path(dir, g_game_home[i], LAUNCHER_PATH);
                break;
            }
        }
    }
}

/* The game last picked, kept in the per-user settings folder by its key. */
static int games_memory_path(char *path, size_t n)
{
    char dir[600];

    if (!recomp_config_user_dir(dir, sizeof dir))
        return 0;
    snprintf(path, n, "%s/launcher_game.txt", dir);
    return 1;
}

static int games_first(void)
{
    char path[700], key[64] = "", here[LAUNCHER_PATH], full[LAUNCHER_PATH];
    FILE *f;
    int i;

    if (games_memory_path(path, sizeof path) && (f = fopen(path, "rb")) != NULL) {
        if (fgets(key, sizeof key, f))
            key[strcspn(key, "\r\n")] = '\0';
        fclose(f);
        for (i = 0; i < launcher_game_count && i < LAUNCHER_GAMES_MAX; i++)
            if (g_game_home[i][0] && !strcmp(launcher_games[i].key, key))
                return i;
    }
    /* Else the one beside this launcher, else the first installed. */
    if (host_exe_path(here, sizeof here)) {
        host_path_dirname(here);
        lhost_full_path(here, full, sizeof full);
        for (i = 0; i < launcher_game_count && i < LAUNCHER_GAMES_MAX; i++)
            if (g_game_home[i][0] && !strcmp(g_game_home[i], full))
                return i;
    }
    for (i = 0; i < launcher_game_count && i < LAUNCHER_GAMES_MAX; i++)
        if (g_game_home[i][0])
            return i;
    return 0;
}

/* Everything the launcher shows becomes game i's: what it is, its settings,
 * its controls, its updater. The game being left keeps what was changed
 * for it, saved first, as Play would. */
/* The window's icon: the one the game's install keeps beside its program
 * (<program>.ico), so the taskbar shows the game picked. */
static void game_window_icon(int i)
{
    char path[LAUNCHER_PATH + 64];

    snprintf(path, sizeof path, "%s/%s.ico", g_game_home[i], launcher_games[i].exe);
    lhost_window_icon(path);
}

static void game_pick(int i)
{
    char path[700];
    FILE *f;

    if (g_release || i < 0 || i >= launcher_game_count || i >= LAUNCHER_GAMES_MAX ||
        !g_game_home[i][0] || (i == g_game && g_game_ready))
        return;
    if (g_game_ready) {
        settings_save();
        bindings_save();
    }
    g_game = i;
    snprintf(g_title_name, sizeof g_title_name, "Xbox game");
    g_title_id = launcher_games[i].title_id;
    g_xbe_found[0] = '\0';
    if (launcher_games[i].widescreen > 0)
        recomp_widescreen_title((RecompWideMode)launcher_games[i].widescreen, -1);
    read_title();
    settings_load();
    bindings_load();
    build_rows();
    rows_for_tab();
#ifdef _WIN32
    if (g_upd == UPD_CHECKING)
        g_upd_redo = 1;
    else if (g_upd != UPD_RUNNING) {
        g_upd = UPD_OFF;
        upd_init();
    }
#endif
    g_game_ready = 1;
    game_window_icon(i);
    if (games_memory_path(path, sizeof path) && (f = fopen(path, "wb")) != NULL) {
        fprintf(f, "%s\n", launcher_games[i].key);
        fclose(f);
    }
}
#endif

/* ---------------------------------------------------- the front end's calls */

void launcher_init(void)
{
    const char *build;

    release_init();
#ifdef LAUNCHER_GAMES
    if (!g_release) {
        games_find();
        g_game = games_first();
        g_title_id = launcher_games[g_game].title_id;
    } else {
        /* A self-building release (release.json) is one game's: that one, built
         * in the player's folder for it, with its own art and defaults. */
        int i;

        for (i = 0; i < launcher_game_count && i < LAUNCHER_GAMES_MAX; i++)
            if (launcher_games[i].title_id == g_title_id) {
                g_game = i;
                break;
            }
        snprintf(g_game_home[g_game], LAUNCHER_PATH, "%s", g_user_dir);
    }
    if (launcher_games[g_game].widescreen > 0)
        recomp_widescreen_title((RecompWideMode)launcher_games[g_game].widescreen, -1);
#endif
    upd_init();
    read_title();
    launcher_art_init(g_title_id);
    settings_load();
    bindings_load();
    build_rows();
#ifdef LAUNCHER_GAMES
    g_game_ready = !g_release;
    game_window_icon(g_game);
#endif
    /* RECOMP_LAUNCHER_TAB=<0..3>: open on that tab (video, input, System
     * Link, about), so a screenshot (RECOMP_LAUNCHER_SHOT) can show it. */
    {
        const char *t = getenv("RECOMP_LAUNCHER_TAB");
        if (t && *t && atoi(t) >= 0 && atoi(t) < TAB_COUNT) {
            g_tab = (Tab)atoi(t);
            g_tab_t = 1.0;
        }
    }
    rows_for_tab();
    /* RECOMP_LAUNCHER_BUILD=<image or folder>: build from it straight away,
     * for a front end that already knows where the disc is, and for a
     * script checking the whole path. */
    build = getenv("RECOMP_LAUNCHER_BUILD");
    if (g_release && build && *build && g_rel == REL_SETUP) {
        snprintf(g_source, sizeof g_source, "%s", build);
        release_start_build();
    }
}

/* The window's title. A title's own project names itself (recomp_add_launcher
 * BRAND: "Timeslip"); otherwise the toolkit's name, then the game's, without
 * its colons ("Turok: Evolution" reads as "Turok Evolution" after the dash). */
#ifdef LAUNCHER_BRAND
const char *launcher_title(void)
{
    return LAUNCHER_BRAND;
}
#else
const char *launcher_title(void)
{
    static char title[sizeof g_title_name + 32];
    size_t n = (size_t)snprintf(title, sizeof title, "Recompose - ");
    const char *c;

    for (c = g_title_name; *c && n + 1 < sizeof title; c++)
        if (*c != ':')
            title[n++] = *c;
    title[n] = '\0';
    return title;
}
#endif

int launcher_mouse_button(int button)
{
    return capture_mouse(button);
}

void launcher_draw(void)
{
    draw();
    if (dlg_open())
        dlg_draw();
}

void launcher_key(int key, int shift)
{
    switch (key) {
    case LKEY_UP:     nav(0, -1, 0, 0, 0); break;
    case LKEY_DOWN:   nav(0,  1, 0, 0, 0); break;
    case LKEY_LEFT:   nav(-1, 0, 0, 0, 0); break;
    case LKEY_RIGHT:  nav(1,  0, 0, 0, 0); break;
    case LKEY_RETURN: nav(0, 0, 1, 0, 0); break;
    case LKEY_ESCAPE: nav(0, 0, 0, 1, 0); break;
    case LKEY_TAB:    nav(0, 0, 0, 0, shift ? -1 : 1); break;
    default:
#ifdef LAUNCHER_HERO
        hx_key(key);
#endif
        break;
    }
}

void launcher_char(unsigned ch)
{
    if (dlg_open()) {
        dlg_char(ch);
        return;
    }
    if (g_release && g_rel != REL_READY) {
        setup_char(ch);
        return;
    }
#ifdef LAUNCHER_HERO
    if (hx_char(ch))                     /* a page over the rows takes it */
        return;
#endif
    /* Typing goes to the System Link tab's text rows; copy there copies
     * the address a host gives out, paste pastes into a row. */
    if (g_tab == TAB_LINK && g_sel < g_link_count && !g_capturing) {
        Row *row = &g_link_rows[g_sel];

        if (ch == 3 && link_can_share()) {
            char share[96];

            link_share_address(share, sizeof share);
            copy_text(share);
        } else if (ch == 22) {
            row_paste(row);
        } else {
            row_type(row, ch);
        }
    }
}

void launcher_click(int mx, int my)
{
    int i;

    if (dlg_open()) {
        dlg_click(mx, my);
        return;
    }
    if (g_release && g_rel != REL_READY) {
        setup_click(mx, my);
        return;
    }
#ifdef LAUNCHER_SHOWCASE
    {
        /* A second click on the same thing within 450 ms is a double one:
         * on a renderer's card, play with it. */
        static uint64_t last_at;
        static int last_x = -100, last_y = -100;
        uint64_t now = lhost_ticks();
        int dbl = now - last_at < 450 && abs(mx - last_x) < 6 && abs(my - last_y) < 6;

        last_at = now; last_x = mx; last_y = my;
        if (sc_click(mx, my, dbl))
            return;
    }
#else
    for (i = 0; i < TAB_COUNT; i++) {
        ThemeRect t = tab_rect(i);

        if (mx >= t.x && mx < t.x + t.w && my >= t.y && my < t.y + t.h)
            set_tab((Tab)i);
    }
#endif
    if (g_tab == TAB_INPUT) {
        int j;

        for (j = 0; j < BIND_ROWS_VISIBLE; j++) {
            ThemeRect rr = row_rect(j);

            rr.h = g_row_pitch - 4 < 46 ? g_row_pitch - 4 : 46;
            if (my >= rr.y && my < rr.y + rr.h && mx >= rr.x &&
                mx < rr.x + rr.w && g_bind_top + j < BIND_TOTAL_ROWS) {
                int k = g_bind_top + j;

                g_sel = j;
                if (k < BIND_HEAD_ROWS) {
                    /* The head rows change on a click: back or forward
                     * on the arrows, forward anywhere else on the row.
                     * (Splitting the whole row in half put both drawn
                     * arrows in the forward half.) */
                    int dir = hit_arrow(rr, mx);

                    nav(dir ? dir : 1, 0, k == BIND_ROW_RESET, 0, 0);
                } else {
#ifdef LAUNCHER_SHOWCASE
                    g_bind_col = (mx >= sc_bind_col_x(rr, 1)) ? 1 : 0;
#else
                    g_bind_col = (mx >= rr.x + 510) ? 1 : 0;
#endif
                    g_capturing = 1;
                    g_capture_armed = 0;
                }
            }
        }
        if (hit_play(mx, my))
            do_play();
        return;
    }
    i = hit_row(mx, my);
    if (i >= 0) {
        int dir = hit_arrow(row_rect(i), mx), count;
        Row *rows = tab_rows(&count);

        g_sel = i;
        /* Back or forward on the arrows; anywhere else on the row steps
         * it forward, which is how a toggle is clicked. A text row only
         * takes the selection, to be typed into. */
        row_move(&rows[i], dir ? dir : 1);
        if (g_tab == TAB_LINK)
            link_rows_changed();
        if (g_tab == TAB_LINK && i < g_link_count && rows[i].kind == ROW_ACTION) {
            link_action(rows[i].action);
            return;
        }
    } else if (g_tab == TAB_LINK && link_can_share() &&
               mx >= g_link_panel.x && mx < g_link_panel.x + g_link_panel.w &&
               my >= g_link_panel.y && my < g_link_panel.y + g_link_panel.h) {
        char share[96];

        link_share_address(share, sizeof share);
        copy_text(share);
    }
    if (hit_play(mx, my))
        do_play();
}

void launcher_hover(int mx, int my)
{
    int i;

    if (dlg_open()) {
        dlg_hover(mx, my);
        return;
    }
#ifdef LAUNCHER_SHOWCASE
    sc_hover_at(mx, my);
    if (g_sc_open < 0)
        return;
#endif
    i = hit_row(mx, my);

    /* The highlight follows the mouse on both lists -- but not away from
     * a row waiting for the key to bind to it. */
    if (i < 0 && !g_capturing)
        i = hit_bind_row(mx, my);
    if (i >= 0 && i != g_sel)
        g_sel = i;
}

/* The wheel scrolls the one list that is longer than the window, the Input
 * tab's, a row a notch. The selection stays on its row while that row is
 * still in view, and the row under the pointer is then lit as a move would
 * light it. The other tabs fit, so the wheel has nothing to do there. */
void launcher_wheel(int rows, int mx, int my)
{
    int last = BIND_TOTAL_ROWS - BIND_ROWS_VISIBLE, top, k;

    if (!rows || g_tab != TAB_INPUT || g_capturing || dlg_open())
        return;
#ifdef LAUNCHER_SHOWCASE
    if (g_sc_open < 0)
        return;
#endif
    if (last < 0)
        last = 0;
    k = g_bind_top + g_sel;
    top = g_bind_top + rows;
    if (top < 0) top = 0;
    if (top > last) top = last;
    if (k < top) k = top;
    if (k >= top + BIND_ROWS_VISIBLE) k = top + BIND_ROWS_VISIBLE - 1;
    g_bind_top = top;
    g_sel = k - top;
    launcher_hover(mx, my);
}

void launcher_tick(void)
{
    int dx, dy, a, b, t;

    g_pulse += 0.006;
    if (g_pulse > 1.0) g_pulse -= 1.0;
    launcher_art_tick();
    if (g_tab_t < 1.0) {
        g_tab_t += 0.12;
        if (g_tab_t > 1.0) g_tab_t = 1.0;
    }
    if (g_tab == TAB_LINK)
        link_tab_tick();
    if (g_rel == REL_BUILDING)
        release_tick();
    upd_tick();
    dlg_tick();
    {
        /* RECOMP_LAUNCHER_PLAY=1 presses PLAY (alone) and =together Play
         * Together's Start Game, about a second after the window opens:
         * for a script checking either start without driving the window. */
        static int ticks;
        const char *play = getenv("RECOMP_LAUNCHER_PLAY");

        if (play && *play && ++ticks == 60) {
            if (!strcmp(play, "together"))
                start_together();
            else
                do_play();
        }
    }
    g_pad_seen = pad_poll(&dx, &dy, &a, &b, &t);
#ifdef LAUNCHER_HERO
    hx_tick();
#endif
    if (g_capturing)
        capture_tick();             /* the press is the answer, not a move */
    else if (g_pad_seen && (dx || dy || a || b || t))
        nav(dx, dy, a, b, t);
    rows_for_tab();
}

void launcher_resize(int w, int h)
{
    g_cw = w;
    g_ch = h;
    if (g_cw > 0 && g_ch > 0)
        theme_begin(g_cw, g_ch);
}
