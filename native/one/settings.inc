/* settings.inc (included by ps5fg.c) - every switch in one readable file, /data/ps5-fg/settings.txt.
 *
 * A switch is still an entry /data/ps5-fg/switches/<name> (on while it exists): about 20 source files read them, here and in
 * the module inside the game, and the in-game menu writes them. None of that changes. This file only keeps one text
 * file in step with those entries, so a person can see what is on and change it by editing one file.
 *
 * The file: one switch a line.
 *     name          the switch is on
 *     #name         the switch is known and off (no space after the #)
 *     ## text       a note or a heading; also allowed after a name on the same line
 * Blank lines, CRLF line ends, trailing spaces and a UTF-8 mark at the start are fine. Anything else is ignored and
 * said once in the loader log.
 *
 * What happens (st_apply_edit, then st_write):
 *   1. settings.txt is compared with settings.applied, the copy of what this payload wrote last. The same bytes: no
 *      one edited it, nothing is applied. Different: a person edited it - and only the lines they CHANGED are applied
 *      (a line whose switch has the same state in both files is left alone). That matters: the file is as old as the
 *      last start, and the in-game menu may have changed other switches since; applying the whole file would undo the
 *      menu's changes. No settings.applied at all: every line of the file is applied.
 *        on:  the folder /data/ps5-fg/switches/<name> is made if it is missing (a folder, as the menu, the profiles and the PC
 *             tools make them - the PC tools list and clear folders only);
 *        off: the entry is removed if it is an empty folder or an empty file. A folder with files in it, a file with
 *             content, a link: left alone and said so.
 *   2. settings.txt is written again from what is really in /data - every known switch, on or off, and any other
 *      switch found - and the same bytes go to settings.applied. So the menu's changes show up at the next start.
 *
 * Safety (this runs with high rights): a name is [a-z0-9.-], at most 48 characters, never with ".." - so a path is
 * always exactly /data/ps5-fg/switches/<name>, nothing above or below it. Logs, lock files, the launcher's own markers and the
 * data folders (st_not_switch) are never made, removed or listed.
 *
 * ST_ROOT, ST_DIR and ST_XML_LIST exist for the host test (tests/settings_test.c). */
#include <dirent.h>

#include "game_patches.h"

#ifndef ST_ROOT
#define ST_ROOT "/data/ps5-fg/switches"
#endif
#ifndef ST_DIR
#define ST_DIR "/data/ps5-fg"
#endif
#ifndef ST_XML_LIST
#define ST_XML_LIST "/data/ps5-fg/logs/ps5-fg-xml-list.txt" /* the players' XML entries, as user_patches.inc lists them */
#endif
#define ST_NAME_MAX 48
#define ST_MAX 320               /* switches listed */
#define ST_FILE_MAX (64u << 10)  /* a settings.txt larger than this is not a person's edit of ours */
#define ST_TEXT_MAX (96u << 10)  /* the file we write */
#define ST_DESC_MAX 112
#define ST_NAME_COL 30           /* the notes start in this column */

enum { ST_G_MODE, ST_G_PICTURE, ST_G_SIZE, ST_G_PATCH, ST_G_XML, ST_G_OVERLAY, ST_G_DIAG, ST_G_OTHER, ST_G_N };
static const char *const ST_GROUPS[ST_G_N] = {"Mode and generator", "Picture", "Upscaling and render size",
                                              "Game patches",       "Your XML patches", "Overlay and launcher",
                                              "Diagnostics",        "Other"};

/* The switches the code reads or writes (grep "/data/ps5-fg/switches/" in native/), each with what its own comment or the
 * README says it does. The game patches' own switches (patch-<id>) are not here: they come from game_patches.h. */
static const struct {
    uint8_t group;
    const char *name, *desc;
} ST_KNOWN[] = {
    /* m3b3/menu.inc (Generator, Mode), loop_label_inline.inc, lsfg_test.cpp, lsfg_hdr.inc */
    {ST_G_MODE, "lsfg", "Generator: LSFG (Lossless Scaling) in place of the motion-vector generator"},
    {ST_G_MODE, "fsr3", "Generator: FSR3 (AMD FSR 3.1 optical flow + frame interpolation)"},
    {ST_G_MODE, "mvfg", "old opt-in for the motion-vector generator (the default now); the menu keeps it in step"},
    {ST_G_MODE, "gens0", "no generated frames (the menu's Mode OFF and UNLOCKED)"},
    {ST_G_MODE, "gens1", "one generated frame for each real one (the menu's Mode 60 -> 120)"},
    {ST_G_MODE, "x2", "forces one generated frame at 120 Hz (for a 60 fps game)"},
    {ST_G_MODE, "off", "frame generation off (the owner's toggle, fg_toggle.py)"},
    {ST_G_MODE, "antilag", "Anti-Lag: the pre-input pacer (live)"},
    {ST_G_MODE, "flow50", "LSFG's optical-flow scale 0.5 (read once, at start)"},
    {ST_G_MODE, "flow75", "LSFG's optical-flow scale 0.75 (read once, at start)"},
    {ST_G_MODE, "flow100", "LSFG's optical-flow scale 1.0 (read once, at start)"},
    {ST_G_MODE, "lsfg-hdr", "LSFG with 10-bit (HDR) buffers, opt-in (live)"},
    {ST_G_MODE, "hdr", "forces the HDR path (the 10-bit detector is skipped)"},
    {ST_G_MODE, "sdr", "forces the SDR path (the 10-bit detector is skipped)"},
    {ST_G_MODE, "nosuspend", "driver speed switch: no suspend point after each submission step"},
    {ST_G_MODE, "nolivestep", "the frame-rate lock no longer follows a Mode changed during play"},
    /* m3b3/mvfg.inc, post_rcas.inc */
    {ST_G_PICTURE, "hudalways", "HUD boxes (minimap, compass) always on, the minimap's own panel shape"},
    {ST_G_PICTURE, "huddetect", "old opt-in, the default now: HUD boxes only while the minimap / compass is seen"},
    {ST_G_PICTURE, "nohudmask", "the fixed HUD rectangles (minimap, compass) off"},
    {ST_G_PICTURE, "nohudextra", "the extra HUD rectangles (status bars, money, vehicle name) off"},
    {ST_G_PICTURE, "noguard", "Character guard off (the player from the real frame inside her outline)"},
    {ST_G_PICTURE, "noheadfix", "the guard's head fix off (LSFG only)"},
    {ST_G_PICTURE, "noshadowedge", "the shadow edge fix off (MOTION and FSR3: the road held still in a band around a car's shadow)"},
    {ST_G_PICTURE, "noshadowhold", "MOTION without r18's shadow hold (the car's shadow under the bumper at speed)"},
    {ST_G_PICTURE, "nostillmean", "MOTION without the still-pixel mean and r5's blend where the UI is known"},
    {ST_G_PICTURE, "motion-nofillfix", "MOTION without #182's fill_fix (holes by frame A's own vectors)"},
    {ST_G_PICTURE, "notemporal", "MOTION without r17's temporal check"},
    {ST_G_PICTURE, "nominimapring", "MOTION: r17/r18 skip the whole bottom-left corner again (a box beside the minimap)"},
    {ST_G_PICTURE, "noexitfix", "MOTION and FSR3 without TEST 5O's exit-band fix (the screen's bottom edge at speed)"},
    {ST_G_PICTURE, "exitdebug", "MOTION and FSR3: the exit band tinted (green kept, yellow thrown out, orange old band, blue other holes)"},
    {ST_G_PICTURE, "noedgetol", "MOTION and FSR3 without the exit band's edge tolerance (the 1 px line along its top at speed)"},
    {ST_G_PICTURE, "noseamfeather", "MOTION and FSR3 without the exit band's seam feather and brightness match"},
    {ST_G_PICTURE, "nobandgain", "MOTION and FSR3 without the exit band's brightness match alone"},
    {ST_G_PICTURE, "nouimask", "UI masks off"},
    {ST_G_PICTURE, "uimaskdebug", "UI masks shown: masked pixels magenta in the generated frames"},
    {ST_G_PICTURE, "nouimotion", "UI motion off: all UI is held, none moved with the world"},
    {ST_G_PICTURE, "nouiover", "without the UI-over-the-generated-world rule"},
    {ST_G_PICTURE, "nostale", "menus: the generated frames are no longer replaced by the nearer real frame"},
    {ST_G_PICTURE, "nocut", "camera cuts: the generated frames are no longer replaced by the nearer real frame"},
    {ST_G_PICTURE, "blend2", "both-visible pixels blended from the two real frames"},
    {ST_G_PICTURE, "rcas-low", "Sharpness (RCAS): low"},
    {ST_G_PICTURE, "rcas-med", "Sharpness (RCAS): medium"},
    {ST_G_PICTURE, "rcas-high", "Sharpness (RCAS): high"},
    {ST_G_PICTURE, "color-subtle", "Color & contrast: subtle"},
    {ST_G_PICTURE, "color-vivid", "Color & contrast: vivid"},
    {ST_G_PICTURE, "color-cinema", "Color & contrast: cinema"},
    /* m3b3/upscale_live.inc (every launch starts native: the module clears these four, unless upscale-keep), one/patches.inc */
    {ST_G_SIZE, "upscaler-taa", "Upscaling > Upscaler: GAME TAA (none: OFF, the game's upscaler as shipped)"},
    {ST_G_SIZE, "output-4k", "Upscaling > Output: 4K (with GAME TAA; none: 1440p)"},
    {ST_G_SIZE, "render-1080", "Upscaling > Render resolution: 1080p"},
    {ST_G_SIZE, "render-720", "Upscaling > Render resolution: 720p"},
    {ST_G_SIZE, "upscale-keep", "Upscaling > Keep after restart: ON (the picks above come back at every launch)"},
    {ST_G_SIZE, "lodbias-auto", "Upscaling > Texture detail: AUTO (the game's texture LOD bias follows the render)"},
    {ST_G_SIZE, "profile-balanced", "launch render resolution: Balanced (58%, 2240x1260)"},
    {ST_G_SIZE, "profile-fast", "launch render resolution: Fast (55%, 2112x1188)"},
    {ST_G_SIZE, "profile-perf", "launch render resolution: Perf (52%, 1984x1116)"},
    /* one/patches.inc, user_patches.inc; m3b3/loop_label_inline.inc (patch-120hz) */
    {ST_G_PATCH, "patch-120hz", "120 Hz output (the menu's Mode)"},
    {ST_G_PATCH, "patch-closefix-off", "leaves out \"Close game fix\" (on by default)"},
    {ST_G_PATCH, "patch-lightgfx-off", "Game patches > Lighter shadows: OFF - leaves out \"Lighter shadows\" (on by itself on a base PS5)"},
    {ST_G_PATCH, "patch-pssr-35-off", "Upscaling > Upscaler: PSSR NATIVE - PSSR at the game's own size (no 35 %, its jitter or texture bias)"},
    {ST_G_PATCH, "patch-pssr-jitter-off", "leaves out the PSSR jitter patch (on by default on a Pro with PSSR)"},
    {ST_G_PATCH, "patch-pssr-lodbias-off", "leaves out the PSSR texture bias patch (on by default on a Pro with PSSR)"},
    {ST_G_PATCH, "patch-ps5-preset-off", "Upscaling > Graphics: PS5 PRO - the Pro's own graphics with PSSR or GAME TAA (default: the base PS5's preset)"},
    {ST_G_PATCH, "nopssr", "PSSR off on a Pro: the game's own upscaler at its own size"},
    {ST_G_PATCH, "allow-weather-fix", "lets the XML \"Weather fix\" run with frame generation (it crashed the game; for testing)"},
    {ST_G_PATCH, "allow-res-patches", "lets XML entries that set the frame rate, output size or render share run (the mod sets these; for testing)"},
    /* m3b3/menu.inc + one/sensors.inc, one/ps5fg.c, native/auto */
    {ST_G_OVERLAY, "stats", "the stats overlay"},
    {ST_G_OVERLAY, "graph", "Tuning > Frame time graph: time between frames on screen, live; each hitch logged to ps5-fg-hitches.txt"},
    /* the menu's look (m3b3/menu.inc menu_write_style): Triangle / Square on the open menu, one at a time */
    {ST_G_OVERLAY, "menu-style-classic", "the in-game menu's look: CLASSIC (none of these on: REFINED)"},
    {ST_G_OVERLAY, "menu-style-refined", "the in-game menu's look: REFINED"},
    {ST_G_OVERLAY, "menu-style-tiles", "the in-game menu's look: TILES"},
    {ST_G_OVERLAY, "menu-style-neon-max", "the in-game menu's look: NEON MAX"},
    {ST_G_OVERLAY, "menu-style-sunset", "the in-game menu's look: SUNSET"},
    {ST_G_OVERLAY, "menu-style-cyber", "the in-game menu's look: CYBER"},
    {ST_G_OVERLAY, "menu-style-clean", "the in-game menu's look: CLEAN"},
    {ST_G_OVERLAY, "menu-style-luxe", "the in-game menu's look: LUXE"},
    {ST_G_OVERLAY, "menu-style-terminal", "the in-game menu's look: TERMINAL"},
    {ST_G_OVERLAY, "menu-style-aurora", "the in-game menu's look: AURORA"},
    {ST_G_OVERLAY, "menu-style-racing", "the in-game menu's look: RACING"},
    {ST_G_OVERLAY, "quiet", "no loading-step notifications on screen"},
    {ST_G_OVERLAY, "noauto", "Auto-launch OFF: launches run without frame generation until the launcher starts again"},
    {ST_G_OVERLAY, "nodbgwait", "frame generation loads at once even while a debugger payload (port 744) runs"},
    /* diagnostics and A/B switches: loop_label_inline.inc, mvfg.inc, fsr3.inc, lsfg_hdr.inc, mvcalib.inc, dcbprobe.inc,
     * padhook.inc, m3b3c.c, one/cave.inc */
    {ST_G_DIAG, "hidegens", "only the real frames are shown, the generation keeps running (A/B)"},
    {ST_G_DIAG, "onecmd", "back to one command buffer in place of the ring (A/B)"},
    {ST_G_DIAG, "nobarrier", "driver: no barrier after each compute dispatch"},
    {ST_G_DIAG, "gate", "the chain gate (off by default: with the GPU saturated it never opened in time)"},
    {ST_G_DIAG, "capture", "frame capture: the next frames shown go to /data/ps5-fg/captures/ps5-cap-*.raw (once per appearance)"},
    {ST_G_DIAG, "replay", "the replay capture (native/tools/replay)"},
    {ST_G_DIAG, "dcbdump", "one dump of what the game submits to the GPU for a frame (the module removes it)"},
    {ST_G_DIAG, "testpad", "remote camera control for unattended tests (read when the module starts)"},
    {ST_G_DIAG, "nopool", "no device-memory pool, as on a base PS5 (when the console reading is wrong)"},
    {ST_G_DIAG, "pool", "the device-memory pool, as on a Pro (when the console reading is wrong)"},
    {ST_G_DIAG, "noearlysnap", "the early motion snapshot off (live)"},
    {ST_G_DIAG, "earlysnap-taa", "the early snapshot with the game's own upscaler (read once at start)"},
    {ST_G_DIAG, "patch-fx-lifetime-off", "L3+R3 effect: its images' lifetimes left as shipped (TAA mode, base PS5)"},
    {ST_G_DIAG, "nofxown", "L3+R3 effect at a lower render: no memory of its own (V0.9 TEST 6 fix off)"},
    {ST_G_DIAG, "nohazefix", "heat-haze input not zeroed after a live render change (#194 off, live)"},
    {ST_G_DIAG, "off-copy", "Mode OFF / UNLOCKED: frames copied as before, not the game's own flip (live)"},
    {ST_G_DIAG, "noevenpace", "flip pacing: no even spreading when the game is slower than the display (live)"},
    {ST_G_DIAG, "noflipspace", "flip pacing off: a block's frames go out back to back as in v0.9 (live)"},
    {ST_G_DIAG, "hitchdump", "test: the last 100 frames' times into ps5-fg-hitches.txt (graph on; once per appearance)"},
    {ST_G_DIAG, "fliptimes", "test: logs when each frame reached the screen (run file line \"flip times\", live)"},
    {ST_G_DIAG, "sharp1-hdr-off", "10-bit (HDR): sharpening per generated frame as before (live)"},
    {ST_G_DIAG, "lsfg-rawcheck", "self-test of the raw-view words: LSFG must look exactly as without them (live)"},
    {ST_G_DIAG, "test-copy", "copy mode: the generated frames are copies of the real one (the generation's GPU cost)"},
    {ST_G_DIAG, "test-noresolve", "the two 4K resolves only copy the real frame (the resolves' GPU cost)"},
    {ST_G_DIAG, "test-nop8", "cost switch: no pass 8 (the hole motion check)"},
    {ST_G_DIAG, "test-nofill", "cost switch: pass 5 without the fill from the hole's border"},
    {ST_G_DIAG, "test-floor", "cost switch: the resolve is the two warped samples blended and nothing else"},
    {ST_G_DIAG, "test-stage2", "cost switch: no depth / motion visibility test"},
    {ST_G_DIAG, "test-stage3", "cost switch: no visibility test, and the resolve as test-floor"},
    {ST_G_DIAG, "test-cavemove", "the launch hook's usual place counts as taken, so it moves (to try the moved hook)"},
    {ST_G_DIAG, "fsr3-noof", "FSR3: skip the optical-flow passes (live)"},
    {ST_G_DIAG, "fsr3-allbarriers", "FSR3: a barrier after every dispatch (live)"},
    {ST_G_DIAG, "fsr3-dbg", "FSR3: each pixel tinted by the branch that made it (live)"},
    {ST_G_DIAG, "fsr3-shadowmove", "FSR3 A/B: shadows on moving ground (compiled out on the console: changes nothing)"},
    {ST_G_DIAG, "fsr3-nofillfix", "FSR3: the old hole fill, without the car bumper fix (live; the fix is on by default)"},
    {ST_G_DIAG, "fsr3-noshadowhold", "FSR3: without MOTION's shadow hold (TEST 5S, PR #145; live)"},
    {ST_G_DIAG, "fsr3-nocarrelight", "FSR3: without the re-light around the car (TEST 5S, PR #145; live)"},
    {ST_G_DIAG, "fsr3-nocarroad", "FSR3: without the road-behind-the-car fill and re-lit one-warp bands (TEST 5S, PR #145; live)"},
    {ST_G_DIAG, "fsr3-nohudpanels", "FSR3: without the phone / stats panel, compass bar and subtitle rules (TEST 5S, PR #145; live)"},
};
/* a switch found in /data that is not in the list: its group by how its name starts */
static const struct {
    const char *start;
    uint8_t group;
    const char *desc;
} ST_STARTS[] = {
    {"profile-s", ST_G_SIZE, "test render size: NN/60 of 4K (NN 27..40)"},
    {"patch-", ST_G_PATCH, ""},
    {"xml-", ST_G_XML, ""},
    {"prof-", ST_G_DIAG, "dev builds only: leaves one part of the block out"},
    {"test-", ST_G_DIAG, ""},
    {"fsr3-", ST_G_DIAG, ""},
};

/* Entries in the switches folder that are NOT switches: the launcher's and the payload's own markers (made and
 * removed by them: autoarm, auto-stop, guard), the data folders, a one-time profile request (profiles.inc removes its
 * folder itself), and every log, lock, list, image or package (by its ending). */
static int st_not_switch(const char *name) {
    static const char *const SAME[] = {"patches", "presets", "autoarm", "auto-stop", "guard", "armed", "auto",
                                       "preset-auto" /* the one-time request for the menu's AUTO preset (profiles.inc) */};
    static const char *const END[] = {".txt", ".pid", ".bin", ".img", ".bak", ".tmp", ".raw", ".zip",
                                      ".elf", ".xml", ".log", ".dll", ".png", ".json", ".applied"};
    const size_t n = strlen(name);
    for (size_t i = 0; i < sizeof(SAME) / sizeof(SAME[0]); i++)
        if (!strcmp(name, SAME[i]))
            return 1;
    for (size_t i = 0; i < sizeof(END) / sizeof(END[0]); i++) {
        const size_t e = strlen(END[i]);
        if (n >= e && !strcmp(name + n - e, END[i]))
            return 1;
    }
#ifdef FG_PROFILE_N
    for (size_t i = 0; i < FG_PROFILE_N; i++)
        if (!strncmp(name, "profile-", 8) && !strcmp(name + 8, FG_PROFILES[i].id))
            return 1;
#endif
    return 0;
}
/* [a-z0-9.-], 1..48 characters, no ".." : nothing that could name another folder */
static int st_name_ok(const char *name) {
    const size_t n = strlen(name);
    if (n == 0 || n > ST_NAME_MAX || strstr(name, "..") != NULL)
        return 0;
    for (size_t i = 0; i < n; i++) {
        const char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-'))
            return 0;
    }
    return 1;
}
/* the one place a switch's path is made: always directly in ST_ROOT (/data/ps5-fg/switches) (callers pass a name st_name_ok accepted) */
static void st_path(char *p, size_t cap, const char *name) {
    snprintf(p, cap, "%s/%s", ST_ROOT, name);
}
static int st_dir_empty(const char *path) {
    DIR *d = opendir(path);
    if (!d)
        return 0;
    int empty = 1;
    for (struct dirent *e; (e = readdir(d)) != NULL;)
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) {
            empty = 0;
            break;
        }
    closedir(d);
    return empty;
}

/* ---- reading a settings file ---- */
struct st_line {
    char name[ST_NAME_MAX + 1];
    uint8_t on;
};
static struct st_line st_new[ST_MAX], st_old[ST_MAX];
static char st_buf_new[ST_FILE_MAX + 1], st_buf_old[ST_FILE_MAX + 1];

/* 0: read (*len bytes, NUL after them); -1: no such file; -2: unreadable or too large */
static int st_read(const char *path, char *buf, size_t cap, size_t *len) {
    *len = 0;
    const int fd = open(path, O_RDONLY);
    if (fd < 0)
        return errno == ENOENT ? -1 : -2;
    size_t n = 0;
    for (;;) {
        const ssize_t k = read(fd, buf + n, cap - n);
        if (k < 0) {
            close(fd);
            return -2;
        }
        if (k == 0)
            break;
        n += (size_t)k;
        if (n == cap) { /* one more byte than a file may have */
            close(fd);
            return -2;
        }
    }
    close(fd);
    buf[n] = 0;
    *len = n;
    return 0;
}
static int st_line_find(const struct st_line *v, int n, const char *name) {
    for (int i = 0; i < n; i++)
        if (!strcmp(v[i].name, name))
            return i;
    return -1;
}
/* The lines of a settings file into v (a name named twice: the later line counts). Returns how many; *bad = lines
 * that are neither a switch, a note nor blank, with the first of them in first_bad (cut short, printable). */
static int st_parse(char *buf, size_t len, struct st_line *v, int *bad, char *first_bad, size_t fb_cap) {
    int n = 0;
    *bad = 0;
    if (fb_cap)
        first_bad[0] = 0;
    char *p = buf, *const end = buf + len;
    if (len >= 3 && (unsigned char)p[0] == 0xef && (unsigned char)p[1] == 0xbb && (unsigned char)p[2] == 0xbf)
        p += 3; /* the UTF-8 mark some editors put first */
    while (p < end) {
        char *eol = memchr(p, '\n', (size_t)(end - p));
        char *next = eol ? eol + 1 : end;
        if (!eol)
            eol = end;
        while (eol > p && (eol[-1] == '\r' || eol[-1] == ' ' || eol[-1] == '\t'))
            eol--;
        *eol = 0;
        char *s = p;
        p = next;
        while (*s == ' ' || *s == '\t')
            s++;
        /* blank, a note ("## ..."), or a "# ..." the way people write a remark: nothing to do */
        if (!*s || (s[0] == '#' && (s[1] == '#' || s[1] == ' ' || s[1] == '\t' || !s[1])))
            continue;
        const int on = s[0] != '#';
        if (!on)
            s++;
        /* the name ends at the first blank; after it only a note may follow */
        char *e = s;
        while (*e && *e != ' ' && *e != '\t')
            e++;
        char *rest = e;
        while (*rest == ' ' || *rest == '\t')
            rest++;
        const int rest_ok = !*rest || (rest[0] == '#' && rest[1] == '#');
        *e = 0;
        if (!rest_ok || !st_name_ok(s) || st_not_switch(s)) {
            if (!(*bad)++ && fb_cap) {
                size_t k = 0;
                for (; s[k] && k + 1 < fb_cap && k < 40; k++)
                    first_bad[k] = (s[k] >= 0x20 && s[k] < 0x7f) ? s[k] : '?';
                first_bad[k] = 0;
            }
            continue;
        }
        int i = st_line_find(v, n, s);
        if (i < 0) {
            if (n >= ST_MAX) {
                (*bad)++;
                continue;
            }
            i = n++;
            memcpy(v[i].name, s, strlen(s) + 1);
        }
        v[i].on = (uint8_t)on;
    }
    return n;
}

/* ---- changing one switch ---- */
/* 1: made; 0: was there already; -1: could not */
static int st_turn_on(const char *name) {
    char p[160];
    struct stat st;
    st_path(p, sizeof(p), name);
    if (lstat(p, &st) == 0)
        return 0;
    if (mkdir(p, 0777) != 0) {
        out("settings: could not make %s (errno %d)\n", p, errno);
        return -1;
    }
    return 1;
}
/* 1: removed; 0: was not there; -1: left alone (said why) */
static int st_turn_off(const char *name) {
    char p[160];
    struct stat st;
    st_path(p, sizeof(p), name);
    if (lstat(p, &st) != 0)
        return 0;
    if (S_ISDIR(st.st_mode)) {
        if (rmdir(p) == 0)
            return 1;
        out("settings: %s is a folder with files in it (or cannot be removed, errno %d): left as it is - the switch "
            "stays on\n", p, errno);
        return -1;
    }
    if (S_ISREG(st.st_mode) && st.st_size == 0) {
        if (unlink(p) == 0)
            return 1;
        out("settings: could not remove %s (errno %d)\n", p, errno);
        return -1;
    }
    out("settings: %s is not an empty file or folder (%s): left as it is - the switch stays on; remove it by hand if "
        "it is one\n", p, S_ISREG(st.st_mode) ? "a file with content" : "a link or a special file");
    return -1;
}
static void st_note(char *list, size_t cap, const char *name) {
    const size_t n = strlen(list);
    if (n + strlen(name) + 2 < cap)
        snprintf(list + n, cap - n, " %s", name);
    else if (n + 5 < cap && (n < 4 || strcmp(list + n - 4, " ...") != 0))
        snprintf(list + n, cap - n, " ...");
}

/* Step 1: a person's edit of settings.txt, applied once. when: for the log ("at the start" / "at the game launch").
 * Returns 1 when the file was not as this payload wrote it (so it is written again), else 0. */
static int st_apply_edit(const char *when) {
    char txt[200], app[200];
    size_t ln = 0, lo = 0;
    snprintf(txt, sizeof(txt), "%s/settings.txt", ST_DIR);
    snprintf(app, sizeof(app), "%s/settings.applied", ST_DIR);
    const int rn = st_read(txt, st_buf_new, sizeof(st_buf_new), &ln);
    if (rn == -1)
        return 1; /* the first run, or the file was deleted: it is written by st_write */
    if (rn != 0) {
        out("settings: %s cannot be read or is larger than %u KiB: not applied, written again\n", txt, ST_FILE_MAX >> 10);
        return 1;
    }
    const int have_old = st_read(app, st_buf_old, sizeof(st_buf_old), &lo) == 0;
    if (have_old && ln == lo && memcmp(st_buf_new, st_buf_old, ln) == 0)
        return 0; /* as this payload wrote it: no edit */
    int bad = 0, bad_old = 0;
    char first_bad[48];
    const int nn = st_parse(st_buf_new, ln, st_new, &bad, first_bad, sizeof(first_bad));
    const int no = have_old ? st_parse(st_buf_old, lo, st_old, &bad_old, NULL, 0) : 0;
    char on[400], off[400];
    on[0] = off[0] = 0;
    int failed = 0;
    for (int i = 0; i < nn; i++) {
        const int j = st_line_find(st_old, no, st_new[i].name);
        if (j >= 0 && st_old[j].on == st_new[i].on)
            continue; /* the person did not change this line: what /data holds now stays (the menu may have changed it) */
        const int r = st_new[i].on ? st_turn_on(st_new[i].name) : st_turn_off(st_new[i].name);
        if (r > 0)
            st_note(st_new[i].on ? on : off, sizeof(on), st_new[i].name);
        else if (r < 0)
            failed++;
    }
    if (on[0] || off[0]) {
        out("settings: settings.txt was edited (%s) - turned on:%s; turned off:%s%s\n", when, on[0] ? on : " none",
            off[0] ? off : " none", failed ? "; some could not be changed (above)" : "");
        fg_edit_applied = 1; /* profiles.inc: a choice - no AUTO over it, no automatic profile after it */
        fg_auto_request_drop("settings.txt was edited");
    } else
        out("settings: settings.txt was edited (%s), but every switch it names is already as it asks%s\n", when,
            failed ? " or could not be changed (above)" : "");
    if (bad)
        out("settings: %d line(s) of settings.txt are not a switch name and were ignored (the first: \"%s\"). A name is "
            "a-z, 0-9, '.' and '-', at most %d characters; a note starts with ##\n", bad, first_bad, ST_NAME_MAX);
    return 1;
}

/* ---- writing the file from what /data holds ---- */
struct st_ent {
    char name[ST_NAME_MAX + 1];
    char desc[ST_DESC_MAX];
    uint8_t group, on;
};
static struct st_ent st_list[ST_MAX];
static int st_n, st_dropped;
static char st_text[ST_TEXT_MAX];

static int st_find(const char *name) {
    for (int i = 0; i < st_n; i++)
        if (!strcmp(st_list[i].name, name))
            return i;
    return -1;
}
static int st_add(const char *name, int group, const char *desc, int on) {
    if (st_n >= ST_MAX) {
        st_dropped++;
        return -1;
    }
    struct st_ent *e = &st_list[st_n];
    snprintf(e->name, sizeof(e->name), "%s", name);
    /* a note is one line of plain characters */
    size_t k = 0;
    for (; desc[k] && k + 1 < sizeof(e->desc); k++)
        e->desc[k] = (desc[k] >= 0x20 && desc[k] < 0x7f) ? desc[k] : ' ';
    e->desc[k] = 0;
    e->group = (uint8_t)group;
    e->on = (uint8_t)on;
    return st_n++;
}
static int st_ent_cmp(const void *a, const void *b) {
    return strcmp(((const struct st_ent *)a)->name, ((const struct st_ent *)b)->name);
}
/* the players' XML entries as the payload listed them at the last game launch: "id<TAB>state<TAB>file<TAB>name..." -
 * so an entry that is off can be seen (and switched on) here too. "na" entries cannot be applied: not listed. */
static void st_add_xml_list(void) {
    static char buf[ST_FILE_MAX + 1];
    size_t len = 0;
    if (st_read(ST_XML_LIST, buf, sizeof(buf), &len) != 0)
        return;
    for (char *p = buf, *nl; p < buf + len; p = nl + 1) {
        nl = memchr(p, '\n', (size_t)(buf + len - p));
        if (!nl)
            nl = buf + len;
        *nl = 0;
        char *f[4] = {p, NULL, NULL, NULL};
        for (int k = 1; k < 4 && f[k - 1]; k++) {
            f[k] = strchr(f[k - 1], '\t');
            if (f[k])
                *f[k]++ = 0;
        }
        if (p[0] == '#' || !f[3] || strlen(f[0]) != 8 || !strcmp(f[1], "na"))
            continue;
        char *e = strchr(f[3], '\t');
        if (e)
            *e = 0;
        char name[ST_NAME_MAX + 1], desc[ST_DESC_MAX];
        snprintf(name, sizeof(name), "xml-%s", f[0]);
        if (!st_name_ok(name) || st_find(name) >= 0)
            continue;
        snprintf(desc, sizeof(desc), "%.48s (%.30s)", f[3], f[2]);
        (void)st_add(name, ST_G_XML, desc, 0);
    }
}
/* every switch: the known ones, then what /data holds */
static void st_collect(void) {
    st_n = st_dropped = 0;
    for (size_t i = 0; i < sizeof(GP_PATCHES) / sizeof(GP_PATCHES[0]); i++) {
        char name[ST_NAME_MAX + 1];
        snprintf(name, sizeof(name), "patch-%s", GP_PATCHES[i].id);
        (void)st_add(name, ST_G_PATCH, GP_PATCHES[i].name, 0);
    }
    for (size_t i = 0; i < sizeof(ST_KNOWN) / sizeof(ST_KNOWN[0]); i++)
        (void)st_add(ST_KNOWN[i].name, ST_KNOWN[i].group, ST_KNOWN[i].desc, 0);
    st_add_xml_list();
    const int known = st_n;
    DIR *d = opendir(ST_ROOT);
    if (!d) {
        out("settings: could not list %s (errno %d)\n", ST_ROOT, errno);
        return;
    }
    for (struct dirent *e; (e = readdir(d)) != NULL;) {
        const char *name = e->d_name;
        if (name[0] == '.')
            continue;
        if (!st_name_ok(name) || st_not_switch(name))
            continue;
        char p[160];
        struct stat st;
        st_path(p, sizeof(p), name);
        if (lstat(p, &st) != 0 || !(S_ISDIR(st.st_mode) || S_ISREG(st.st_mode)))
            continue;
        const int i = st_find(name);
        if (i >= 0) {
            st_list[i].on = 1; /* a switch the code reads: on however it was made (the code only asks "is it there") */
            continue;
        }
        if (S_ISDIR(st.st_mode) && !st_dir_empty(p))
            continue; /* a folder with files in it and no switch's name: someone's data, not ours to list */
        int group = ST_G_OTHER;
        const char *desc = "";
        for (size_t k = 0; k < sizeof(ST_STARTS) / sizeof(ST_STARTS[0]); k++)
            if (!strncmp(name, ST_STARTS[k].start, strlen(ST_STARTS[k].start))) {
                group = ST_STARTS[k].group;
                desc = ST_STARTS[k].desc;
                break;
            }
        (void)st_add(name, group, desc, 1);
    }
    closedir(d);
    /* a folder is listed in no fixed order: the found ones by name, so the same /data always gives the same file */
    qsort(st_list + known, (size_t)(st_n - known), sizeof(st_list[0]), st_ent_cmp);
}
static int st_put(size_t *n, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static int st_put(size_t *n, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const int k = vsnprintf(st_text + *n, sizeof(st_text) - *n, fmt, ap);
    va_end(ap);
    if (k < 0 || (size_t)k >= sizeof(st_text) - *n)
        return -1;
    *n += (size_t)k;
    return 0;
}
static int st_save(const char *path, const char *text, size_t len) {
    char tmp[220];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    const int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        return -1;
    size_t done = 0;
    while (done < len) {
        const ssize_t k = write(fd, text + done, len - done);
        if (k <= 0)
            break;
        done += (size_t)k;
    }
    if (close(fd) != 0 || done != len || rename(tmp, path) != 0) {
        (void)unlink(tmp);
        return -1;
    }
    return 0;
}
/* Step 2: settings.txt and settings.applied from what /data holds. say: one line in the log. */
static void st_write(int say) {
    char txt[200], app[200];
    snprintf(txt, sizeof(txt), "%s/settings.txt", ST_DIR);
    snprintf(app, sizeof(app), "%s/settings.applied", ST_DIR);
    (void)mkdir(ST_DIR, 0777);
    st_collect();
    size_t n = 0;
    int bad = st_put(&n,
                     "## Frame generation settings - every switch, one a line. Edit and save this file, then start frame\n"
                     "## generation again (send the payload, or let the launcher do it): your changes are applied once.\n"
                     "##     name       the switch is on\n"
                     "##     #name      the switch is off (take the # away to turn it on; no space after the #)\n"
                     "## Lines starting with ## are notes. This file is written again at every start from what is really\n"
                     "## switched on - the in-game menu's changes included - so notes of your own are not kept.\n");
    int on = 0;
    for (int g = 0; g < ST_G_N && !bad; g++) {
        int any = 0;
        for (int i = 0; i < st_n && !bad; i++) {
            const struct st_ent *e = &st_list[i];
            if (e->group != g)
                continue;
            if (!any++)
                bad |= st_put(&n, "\n## %s\n", ST_GROUPS[g]);
            char first[ST_NAME_MAX + 2];
            snprintf(first, sizeof(first), "%s%s", e->on ? "" : "#", e->name);
            if (e->desc[0])
                bad |= st_put(&n, "%-*s ## %s\n", ST_NAME_COL, first, e->desc);
            else
                bad |= st_put(&n, "%s\n", first);
            on += e->on;
        }
    }
    /* Both files or neither: with only one of them written the next start would take the difference between an old and
     * a new file for a person's edit. Without the files nothing is applied and they are simply written again. */
    if (bad || st_save(app, st_text, n) != 0 || st_save(txt, st_text, n) != 0) {
        (void)unlink(txt);
        (void)unlink(app);
        out("settings: could not write %s (errno %d): the switches in %s are as they were, the file is written at the "
            "next start\n", txt, errno, ST_ROOT);
        return;
    }
    if (st_dropped)
        out("settings: more than %d switches: %d found in %s are not in the file\n", ST_MAX, st_dropped, ST_ROOT);
    if (say)
        out("settings: %s written - %d switch(es) on, %d listed\n", txt, on, st_n);
}
/* the switches that are on, in one line (for the report bundle): after st_write */
static void st_on_line(char *dst, size_t cap) {
    dst[0] = 0;
    for (int i = 0; i < st_n; i++)
        if (st_list[i].on)
            st_note(dst, cap, st_list[i].name);
}
/* The game was just launched (one_patch_game, before any switch is read for it). The payload may have been waiting
 * for this launch since long before - the auto-launcher arms it as soon as the last game closes - so a file edited in
 * between is applied here, not one launch late. Quiet when nothing was edited. */
static void st_at_game_launch(void) {
    if (st_apply_edit("at the game launch"))
        st_write(0);
}
