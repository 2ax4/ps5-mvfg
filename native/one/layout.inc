/* layout.inc (included by ps5fg.c) - everything this project keeps on the console lives in one folder:
 *
 *   /data/ps5-fg/
 *       settings.txt, settings.applied, report.zip   (settings.inc, report.inc)
 *       switches/<name>     the on/off switches: an empty folder (a few are small files) per setting that is on
 *       patches/            the player's own XML patches
 *       presets/            the player's saved menu presets
 *       logs/               every log (the module sends the prebuilt driver's loose /data/ps5-*.txt here too)
 *       state/              lock files and the lists the menu reads
 *       lossless/           the player's Lossless.dll
 *       cache/              module.img, rewritten at each launch
 *       captures/           captured frames
 *
 * Before 2026-12-04 the same things were loose in /data: /data/ps5-fg-<name> switches and folders,
 * /data/ps5-framegen-logs, /data/ps5-lsfg, loose ps5-*.txt logs and ps5-cap-* captures. fg_layout_migrate() runs first
 * at every start: it makes the folders and moves whatever an earlier version left into them (a console that also runs
 * an older payload gets it moved again at the next start of this one). Only names this project made are touched:
 * other homebrew in /data is left alone. Where both an old and a new copy exist, the new layout's copy is kept, except
 * for logs, where the old file is newer by definition (an older payload wrote it after this one last ran).
 * FG_HOME and FG_OLD_ROOT exist for the host test (tests/layout_test.c). */
#ifndef FG_HOME
#define FG_HOME "/data/ps5-fg"
#endif
#ifndef FG_OLD_ROOT
#define FG_OLD_ROOT "/data"
#endif
static const char *const FG_LAYOUT_DIRS[] = {"", "/logs", "/switches", "/state", "/patches",
                                             "/presets", "/lossless", "/cache", "/captures"};
static int g_lay_moved, g_lay_dropped, g_lay_left;
static char g_lay_note[480];
static size_t g_lay_note_n;

static void lay_note(const char *what) {
    const int k = snprintf(g_lay_note + g_lay_note_n, sizeof(g_lay_note) - g_lay_note_n, "%s%s",
                           g_lay_note_n ? ", " : "", what);
    if (k > 0 && (size_t)k < sizeof(g_lay_note) - g_lay_note_n)
        g_lay_note_n += (size_t)k;
}
static int lay_exists(const char *p) {
    struct stat st;
    return lstat(p, &st) == 0;
}
static int lay_is_dir(const char *p) {
    struct stat st;
    return lstat(p, &st) == 0 && S_ISDIR(st.st_mode);
}
/* an empty folder or a file: gone */
static void lay_drop(const char *p) {
    if ((lay_is_dir(p) ? rmdir(p) : unlink(p)) == 0)
        g_lay_dropped++;
    else
        g_lay_left++;
}
/* from -> to, when `to` is there already: LAY_REPLACE replaces it (files only), LAY_KEEP_NEW drops `from` (a file or
 * an empty folder; one with files in it is left), LAY_KEEP_BOTH leaves `from` where it is (the player's own files) */
enum { LAY_REPLACE, LAY_KEEP_NEW, LAY_KEEP_BOTH };
static void lay_move(const char *from, const char *to, int keep_new) {
    if (lay_exists(to)) {
        if (keep_new == LAY_KEEP_BOTH) {
            g_lay_left++;
            return;
        }
        if (keep_new == LAY_KEEP_NEW) {
            if (!lay_is_dir(from))
                lay_drop(from);
            else if (rmdir(from) == 0)
                g_lay_dropped++;
            else
                g_lay_left++; /* a folder with files in it: not ours to throw away */
            return;
        }
        if (lay_is_dir(to)) {
            g_lay_left++;
            return;
        }
    }
    if (rename(from, to) == 0)
        g_lay_moved++;
    else
        g_lay_left++;
}
/* every entry of the folder `from` moved into the folder `to`, then `from` removed if it is empty */
static void lay_move_contents(const char *from, const char *to, int keep_new) {
    DIR *d = opendir(from);
    if (!d)
        return;
    char a[512], b[512];
    for (struct dirent *e; (e = readdir(d)) != NULL;) {
        if (e->d_name[0] == '.' && (!e->d_name[1] || (e->d_name[1] == '.' && !e->d_name[2])))
            continue;
        snprintf(a, sizeof(a), "%s/%s", from, e->d_name);
        snprintf(b, sizeof(b), "%s/%s", to, e->d_name);
        lay_move(a, b, keep_new);
    }
    closedir(d);
    (void)rmdir(from);
}
static int lay_ends(const char *s, const char *end) {
    const size_t n = strlen(s), e = strlen(end);
    return n >= e && !strcmp(s + n - e, end);
}
static int lay_starts(const char *s, const char *start) { return !strncmp(s, start, strlen(start)); }

/* the old /data/ps5-fg-<rest> entries that were not switches */
static const char *const LAY_STATE[] = {"armed.pid", "auto.pid", "preset-list.txt", "xml-list.txt", "uimask-ok.txt"};
static const char *const LAY_SWITCH_FILES[] = {"uidesc.txt", "thunt.txt"}; /* switches that are small files */
/* the old capture request folders: a capture starts when its folder APPEARS, so an old one is only a leftover */
static const char *const LAY_OLD_TRIGGERS[] = {"ps5-mv-capture", "ps5-mv-calib", "ps5-ui-capture", "ps5-ui-motion"};

static void lay_one(const char *name) {
    char from[512], to[512];
    snprintf(from, sizeof(from), FG_OLD_ROOT "/%s", name);
    if (lay_starts(name, "ps5-fg-")) {
        const char *rest = name + 7;
        if (!rest[0])
            return;
        if (!strcmp(rest, "patches") || !strcmp(rest, "presets")) { /* the player's files: theirs, kept */
            snprintf(to, sizeof(to), FG_HOME "/%s", rest);
            lay_move_contents(from, to, LAY_KEEP_BOTH);
            if (!lay_exists(from)) /* (a clash left a file there: counted by lay_move) */
                lay_note(rest);
            return;
        }
        for (size_t i = 0; i < sizeof(LAY_STATE) / sizeof(LAY_STATE[0]); i++)
            if (!strcmp(rest, LAY_STATE[i])) {
                snprintf(to, sizeof(to), FG_HOME "/state/%s", rest);
                lay_move(from, to, LAY_REPLACE);
                return;
            }
        int sw_file = 0;
        for (size_t i = 0; i < sizeof(LAY_SWITCH_FILES) / sizeof(LAY_SWITCH_FILES[0]); i++)
            sw_file |= !strcmp(rest, LAY_SWITCH_FILES[i]);
        if (!sw_file && !lay_is_dir(from)) { /* an old loose log (ps5-fg-loader.txt, ps5-fg-auto.txt, ...) */
            snprintf(to, sizeof(to), FG_HOME "/logs/%s", name);
            lay_move(from, to, LAY_KEEP_NEW); /* older than the logs folder's own copy */
            return;
        }
        snprintf(to, sizeof(to), FG_HOME "/switches/%s", rest); /* a switch */
        lay_move(from, to, LAY_KEEP_NEW);
        return;
    }
    if (!strcmp(name, "ps5-framegen-logs")) {
        snprintf(to, sizeof(to), FG_HOME "/logs");
        lay_move_contents(from, to, LAY_REPLACE);
        lay_note("logs");
        return;
    }
    if (!strcmp(name, "ps5-lsfg")) {
        char a[600];
        snprintf(a, sizeof(a), "%s/Lossless.dll", from);
        if (lay_exists(a)) {
            snprintf(to, sizeof(to), FG_HOME "/lossless/Lossless.dll");
            lay_move(a, to, LAY_KEEP_NEW);
            lay_note("Lossless.dll");
        }
        snprintf(a, sizeof(a), "%s/module.img", from); /* ours, rewritten at every launch */
        if (lay_exists(a))
            lay_drop(a);
        snprintf(to, sizeof(to), FG_HOME "/logs");
        lay_move_contents(from, to, LAY_REPLACE); /* anything else in it */
        return;
    }
    for (size_t i = 0; i < sizeof(LAY_OLD_TRIGGERS) / sizeof(LAY_OLD_TRIGGERS[0]); i++)
        if (!strcmp(name, LAY_OLD_TRIGGERS[i])) {
            lay_drop(from);
            return;
        }
    /* the loose files the module and its driver wrote straight into /data */
    if (lay_starts(name, "ps5-cap-") || lay_starts(name, "ps5-mv-") || lay_starts(name, "ps5-ui-") ||
        lay_starts(name, "ps5-uimo-") || lay_starts(name, "ps5-up-")) {
        if (lay_is_dir(from))
            return;
        snprintf(to, sizeof(to), FG_HOME "/captures/%s", name);
        lay_move(from, to, LAY_REPLACE);
        return;
    }
    if ((lay_starts(name, "ps5-lsfg-") && lay_ends(name, ".txt")) || !strcmp(name, "ps5-worker.txt") ||
        lay_starts(name, "ps5-isa") || !strcmp(name, "ps5-heap.txt") || lay_starts(name, "ps5-hang") ||
        !strcmp(name, "ps5-devmem.txt") || lay_starts(name, "ps5-fwprobe")) {
        if (lay_is_dir(from))
            return;
        snprintf(to, sizeof(to), FG_HOME "/logs/%s", name);
        lay_move(from, to, LAY_REPLACE);
    }
}

/* first thing at the start, before any log is written (the summary is logged later: fg_layout_report) */
static void fg_layout_migrate(void) {
    char p[160];
    for (size_t i = 0; i < sizeof(FG_LAYOUT_DIRS) / sizeof(FG_LAYOUT_DIRS[0]); i++) {
        snprintf(p, sizeof(p), FG_HOME "%s", FG_LAYOUT_DIRS[i]);
        (void)mkdir(p, 0777);
    }
    /* the names first, then the moves: renaming while reading a folder can skip or repeat entries */
    enum { LAY_MAX = 256 };
    static char names[LAY_MAX][64];
    int n = 0;
    DIR *d = opendir(FG_OLD_ROOT);
    if (!d)
        return;
    for (struct dirent *e; n < LAY_MAX && (e = readdir(d)) != NULL;) {
        const char *s = e->d_name;
        if (!lay_starts(s, "ps5-") || strlen(s) >= sizeof(names[0]))
            continue;
        memcpy(names[n++], s, strlen(s) + 1); /* shorter than names[0]: checked above */
    }
    closedir(d);
    for (int i = 0; i < n; i++)
        lay_one(names[i]);
}
static void fg_layout_report(void) {
    if (!g_lay_moved && !g_lay_dropped && !g_lay_left)
        return;
    out("layout: an earlier version's files moved into " FG_HOME " - %d moved, %d leftovers removed%s%s%s\n",
        g_lay_moved, g_lay_dropped, g_lay_note_n ? " (" : "", g_lay_note, g_lay_note_n ? ")" : "");
    if (g_lay_left)
        out("layout: %d old entr%s left where %s (a folder with files in it, or the new place taken): see "
            FG_OLD_ROOT "/ps5-fg-* and " FG_OLD_ROOT "/ps5-*\n",
            g_lay_left, g_lay_left == 1 ? "y" : "ies", g_lay_left == 1 ? "it was" : "they were");
}
