/* report.inc (included by ps5fg.c) - one file to send with a problem report: /data/ps5-fg/report.zip.
 *
 * Written at every start of the payload (the one before is kept as report-prev.zip). Inside, in this order:
 *   report.txt      what this is: the date, the build, the console, the switches that are on, the players' XML patch
 *                   files, what is in the bundle and what was left out, and the last lines of the last session's
 *                   loader log and of the module's log;
 *   logs/<name>     every .txt file of /data/ps5-framegen-logs up to 2 MiB (not the .raw captures, nothing larger);
 *   settings.txt    /data/ps5-fg/settings.txt (settings.inc).
 * At most 64 files and 16 MiB in all: when the logs are more than that, the newest ones go in and report.txt names the
 * rest.
 *
 * The zip is written here, with no library: every file stored as it is (no compression), with its CRC-32, a local
 * header, the central directory and the end record - what unzip and Python's zipfile need.
 *
 * Nothing here may stop the launch: every failure is one line in the loader log and the bundle is left out. The new
 * zip is written to a .tmp name first, so a failure half way leaves the last good bundle where it was.
 *
 * RP_DIR, RP_LOGS, RP_XML_DIR and RP_PSP_XML exist for the host test (tests/report_test.c). */
#include <dirent.h>
#include <strings.h>

#ifndef RP_DIR
#define RP_DIR "/data/ps5-fg"
#endif
#ifndef RP_LOGS
#define RP_LOGS "/data/ps5-framegen-logs"
#endif
#ifndef RP_XML_DIR
#define RP_XML_DIR "/data/ps5-fg-patches" /* the players' XML patch files (user_patches.inc) */
#endif
#ifndef RP_PSP_XML
#define RP_PSP_XML "/data/user/patches/xml_prospero/" TITLE_ID ".xml" /* the PS Patch System's file */
#endif
#define RP_MAX_FILES 64             /* in the zip, report.txt and settings.txt included */
#define RP_MAX_FILE (2u << 20)      /* one file */
#define RP_MAX_TOTAL (16u << 20)    /* all of them */
#define RP_SCAN_MAX 256             /* .txt files looked at in the logs folder */
#define RP_TAIL_LINES 40
#define RP_TAIL_BYTES (24u << 10)   /* 40 lines are searched in a file's last 24 KiB */
#define RP_TXT_MAX (128u << 10)     /* report.txt */
#define RP_SKIP_SHOWN 40            /* left-out files named in report.txt; the rest are counted */

/* ---- the zip ---- */
struct rp_zent {
    char name[128];
    uint32_t crc, size, off;
    uint16_t dtime, ddate;
};
static struct rp_zent rp_zents[RP_MAX_FILES];
static int rp_zn;
static uint32_t rp_zoff;

static uint32_t rp_crc32(const uint8_t *p, size_t n) {
    static uint32_t table[256];
    if (!table[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1u) ? 0xedb88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
    uint32_t c = 0xffffffffu;
    for (size_t i = 0; i < n; i++)
        c = table[(c ^ p[i]) & 0xffu] ^ (c >> 8);
    return c ^ 0xffffffffu;
}
/* the zip's numbers are little-endian whatever the machine */
static uint8_t *rp_p16(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8);
    return p + 2;
}
static uint8_t *rp_p32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8), p[2] = (uint8_t)(v >> 16), p[3] = (uint8_t)(v >> 24);
    return p + 4;
}
static int rp_wr(int fd, const void *buf, size_t n) {
    const uint8_t *p = buf;
    while (n) {
        const ssize_t k = write(fd, p, n);
        if (k <= 0)
            return -1;
        p += k;
        n -= (size_t)k;
    }
    return 0;
}
/* a file's time as the zip keeps it (2-second steps, from 1980; the console's clock as UTC) */
static void rp_dos_time(time_t t, uint16_t *dtime, uint16_t *ddate) {
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    if (!gmtime_r(&t, &tm) || tm.tm_year < 80) {
        *dtime = 0;
        *ddate = (uint16_t)((0 << 9) | (1 << 5) | 1); /* 1980-01-01 */
        return;
    }
    *dtime = (uint16_t)((tm.tm_hour << 11) | (tm.tm_min << 5) | (tm.tm_sec / 2));
    *ddate = (uint16_t)(((tm.tm_year - 80) << 9) | ((tm.tm_mon + 1) << 5) | tm.tm_mday);
}
/* one stored file: its local header, then its bytes */
static int rp_zip_add(int fd, const char *name, const uint8_t *data, uint32_t len, time_t mtime) {
    if (rp_zn >= RP_MAX_FILES || strlen(name) >= sizeof(rp_zents[0].name))
        return -1;
    struct rp_zent *z = &rp_zents[rp_zn];
    snprintf(z->name, sizeof(z->name), "%s", name);
    z->crc = rp_crc32(data, len);
    z->size = len;
    z->off = rp_zoff;
    rp_dos_time(mtime, &z->dtime, &z->ddate);
    const uint32_t nl = (uint32_t)strlen(z->name);
    uint8_t h[30], *p = h;
    p = rp_p32(p, 0x04034b50u); /* local file header */
    p = rp_p16(p, 10);          /* version needed: 1.0, a stored file */
    p = rp_p16(p, 0);           /* flags */
    p = rp_p16(p, 0);           /* method: stored */
    p = rp_p16(p, z->dtime);
    p = rp_p16(p, z->ddate);
    p = rp_p32(p, z->crc);
    p = rp_p32(p, len); /* size in the zip */
    p = rp_p32(p, len); /* size of the file */
    p = rp_p16(p, nl);
    p = rp_p16(p, 0); /* no extra field */
    if (rp_wr(fd, h, sizeof(h)) != 0 || rp_wr(fd, z->name, nl) != 0 || rp_wr(fd, data, len) != 0)
        return -1;
    rp_zoff += (uint32_t)sizeof(h) + nl + len;
    rp_zn++;
    return 0;
}
/* the central directory (one record a file) and the end record */
static int rp_zip_end(int fd) {
    const uint32_t cd_off = rp_zoff;
    uint32_t cd_len = 0;
    for (int i = 0; i < rp_zn; i++) {
        const struct rp_zent *z = &rp_zents[i];
        const uint32_t nl = (uint32_t)strlen(z->name);
        uint8_t h[46], *p = h;
        p = rp_p32(p, 0x02014b50u); /* central directory record */
        p = rp_p16(p, 20);          /* made by: 2.0, MS-DOS attributes */
        p = rp_p16(p, 10);          /* version needed */
        p = rp_p16(p, 0);           /* flags */
        p = rp_p16(p, 0);           /* method: stored */
        p = rp_p16(p, z->dtime);
        p = rp_p16(p, z->ddate);
        p = rp_p32(p, z->crc);
        p = rp_p32(p, z->size);
        p = rp_p32(p, z->size);
        p = rp_p16(p, nl);
        p = rp_p16(p, 0); /* extra */
        p = rp_p16(p, 0); /* comment */
        p = rp_p16(p, 0); /* disk */
        p = rp_p16(p, 0); /* internal attributes */
        p = rp_p32(p, 0); /* external attributes */
        p = rp_p32(p, z->off);
        if (rp_wr(fd, h, sizeof(h)) != 0 || rp_wr(fd, z->name, nl) != 0)
            return -1;
        cd_len += (uint32_t)sizeof(h) + nl;
    }
    uint8_t e[22], *p = e;
    p = rp_p32(p, 0x06054b50u); /* end of central directory */
    p = rp_p16(p, 0);           /* this disk */
    p = rp_p16(p, 0);           /* the directory's disk */
    p = rp_p16(p, (uint32_t)rp_zn);
    p = rp_p16(p, (uint32_t)rp_zn);
    p = rp_p32(p, cd_len);
    p = rp_p32(p, cd_off);
    p = rp_p16(p, 0); /* no comment */
    return rp_wr(fd, e, sizeof(e));
}

/* ---- report.txt ---- */
static char rp_txt[RP_TXT_MAX];
static size_t rp_txt_n;
static void rp_add(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void rp_add(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const int k = vsnprintf(rp_txt + rp_txt_n, sizeof(rp_txt) - rp_txt_n, fmt, ap);
    va_end(ap);
    if (k > 0)
        rp_txt_n = (size_t)k < sizeof(rp_txt) - rp_txt_n ? rp_txt_n + (size_t)k : sizeof(rp_txt) - 1; /* full: cut */
}
static void rp_stamp(time_t t, char *s, size_t cap) {
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    if (!gmtime_r(&t, &tm) || strftime(s, cap, "%Y-%m-%d %H:%M:%S", &tm) == 0)
        snprintf(s, cap, "?");
}
/* the last RP_TAIL_LINES lines of a log, under a heading */
static void rp_tail(const char *path, const char *shown) {
    static char buf[RP_TAIL_BYTES + 1];
    const int fd = open(path, O_RDONLY);
    if (fd < 0) {
        rp_add("\n--- %s: not there ---\n", shown);
        return;
    }
    struct stat st;
    off_t from = 0;
    if (fstat(fd, &st) == 0 && st.st_size > (off_t)RP_TAIL_BYTES)
        from = st.st_size - (off_t)RP_TAIL_BYTES;
    size_t n = 0;
    if (lseek(fd, from, SEEK_SET) == from)
        for (ssize_t k; n < RP_TAIL_BYTES && (k = read(fd, buf + n, RP_TAIL_BYTES - n)) > 0;)
            n += (size_t)k;
    close(fd);
    buf[n] = 0;
    /* back from the end over RP_TAIL_LINES line ends (the file's own last one does not count) */
    size_t s = n;
    int lines = 0;
    while (s > 0) {
        if (buf[s - 1] == '\n' && s != n && ++lines == RP_TAIL_LINES)
            break;
        s--;
    }
    if (s == 0 && from > 0) { /* fewer lines than asked in what was read: do not start in the middle of one */
        const char *nl = memchr(buf, '\n', n);
        s = nl ? (size_t)(nl - buf) + 1 : n;
    }
    rp_add("\n--- the last %d lines of %s ---\n", RP_TAIL_LINES, shown);
    /* as text: a log is text, but a byte that is not must not cut report.txt short */
    for (size_t i = s; i < n && rp_txt_n + 2 < sizeof(rp_txt); i++)
        rp_txt[rp_txt_n++] = buf[i] ? buf[i] : ' ';
    rp_txt[rp_txt_n] = 0;
    if (n > s && buf[n - 1] != '\n')
        rp_add("\n");
}

/* ---- which logs go in ---- */
struct rp_file {
    char name[96];
    uint64_t size;
    time_t mtime;
    uint8_t pick;
    const char *why; /* left out: why */
};
static struct rp_file rp_files[RP_SCAN_MAX];
static int rp_nfiles, rp_unscanned;

static int rp_by_newest(const void *a, const void *b) {
    const struct rp_file *x = a, *y = b;
    if (x->mtime != y->mtime)
        return x->mtime > y->mtime ? -1 : 1;
    return strcmp(x->name, y->name);
}
static int rp_by_name(const void *a, const void *b) {
    return strcmp(((const struct rp_file *)a)->name, ((const struct rp_file *)b)->name);
}
static int rp_cmp_str(const void *a, const void *b) {
    return strcmp((const char *)a, (const char *)b);
}
/* the .txt files of the logs folder; the newest first into the bundle while it has room, then all in name order */
static void rp_pick_logs(void) {
    rp_nfiles = rp_unscanned = 0;
    DIR *d = opendir(RP_LOGS);
    if (!d)
        return;
    for (struct dirent *e; (e = readdir(d)) != NULL;) {
        const size_t l = strlen(e->d_name);
        if (l < 5 || e->d_name[0] == '.' || strcasecmp(e->d_name + l - 4, ".txt") != 0)
            continue;
        char p[400];
        struct stat st;
        snprintf(p, sizeof(p), "%s/%s", RP_LOGS, e->d_name);
        if (lstat(p, &st) != 0 || !S_ISREG(st.st_mode))
            continue; /* regular files only: never through a link */
        if (rp_nfiles >= RP_SCAN_MAX || l >= sizeof(rp_files[0].name)) {
            rp_unscanned++;
            continue;
        }
        struct rp_file *f = &rp_files[rp_nfiles++];
        memcpy(f->name, e->d_name, l + 1);
        f->size = (uint64_t)st.st_size;
        f->mtime = st.st_mtime;
        f->pick = 0;
        f->why = NULL;
    }
    closedir(d);
    qsort(rp_files, (size_t)rp_nfiles, sizeof(rp_files[0]), rp_by_newest);
    /* room is kept for report.txt and settings.txt: two files, and their bytes */
    uint64_t total = RP_TXT_MAX + (64u << 10);
    int count = 2;
    for (int i = 0; i < rp_nfiles; i++) {
        struct rp_file *f = &rp_files[i];
        if (f->size > RP_MAX_FILE)
            f->why = "larger than 2 MiB";
        else if (count >= RP_MAX_FILES)
            f->why = "the bundle holds 64 files (the newest logs went in)";
        else if (total + f->size > RP_MAX_TOTAL)
            f->why = "the bundle holds 16 MiB (the newest logs went in)";
        else {
            f->pick = 1;
            count++;
            total += f->size;
        }
    }
    qsort(rp_files, (size_t)rp_nfiles, sizeof(rp_files[0]), rp_by_name);
}
/* the players' XML patch files that are there (names and sizes; the files themselves are not bundled) */
static void rp_list_xml(void) {
    struct stat st;
    int n = 0;
    rp_add("your XML patch files:");
    if (stat(RP_PSP_XML, &st) == 0 && S_ISREG(st.st_mode)) {
        const char *base = strrchr(RP_PSP_XML, '/');
        rp_add(" xml_prospero/%s (%lu bytes)", base ? base + 1 : RP_PSP_XML, (unsigned long)st.st_size);
        n++;
    }
    static char names[16][64];
    int nn = 0;
    DIR *d = opendir(RP_XML_DIR);
    if (d) {
        for (struct dirent *e; (e = readdir(d)) != NULL && nn < 16;) {
            const size_t l = strlen(e->d_name);
            if (l > 4 && l < sizeof(names[0]) && strcasecmp(e->d_name + l - 4, ".xml") == 0)
                memcpy(names[nn++], e->d_name, l + 1);
        }
        closedir(d);
    }
    qsort(names, (size_t)nn, sizeof(names[0]), rp_cmp_str);
    for (int i = 0; i < nn; i++) {
        char p[400];
        snprintf(p, sizeof(p), "%s/%s", RP_XML_DIR, names[i]);
        if (stat(p, &st) != 0)
            continue;
        rp_add("%s ps5-fg-patches/%s (%lu bytes)", n ? "," : "", names[i], (unsigned long)st.st_size);
        n++;
    }
    rp_add("%s\n", n ? "" : " none");
}
/* a whole file (at most cap bytes of it) into memory; NULL when it cannot be read */
static uint8_t *rp_slurp(const char *path, size_t cap, uint32_t *len) {
    *len = 0;
    const int fd = open(path, O_RDONLY);
    if (fd < 0)
        return NULL;
    uint8_t *buf = malloc(cap ? cap : 1);
    if (!buf) {
        close(fd);
        return NULL;
    }
    size_t n = 0;
    for (ssize_t k; n < cap && (k = read(fd, buf + n, cap - n)) > 0;)
        n += (size_t)k;
    close(fd);
    *len = (uint32_t)n;
    return buf;
}

/* The bundle. head: the labelled lines the caller knows (build, firmware, console, game), each ending in a newline.
 * switches_on: the names that are on, each with a blank in front (settings.inc st_on_line). */
static void rp_bundle(const char *head, const char *switches_on) {
    char zip[200], prev[200], tmp[200], settings[200], p[400], when[32];
    snprintf(zip, sizeof(zip), "%s/report.zip", RP_DIR);
    snprintf(prev, sizeof(prev), "%s/report-prev.zip", RP_DIR);
    snprintf(tmp, sizeof(tmp), "%s/report.zip.tmp", RP_DIR);
    snprintf(settings, sizeof(settings), "%s/settings.txt", RP_DIR);
    (void)mkdir(RP_DIR, 0777);
    rp_pick_logs();

    struct stat sst;
    const int have_settings = lstat(settings, &sst) == 0 && S_ISREG(sst.st_mode) && (uint64_t)sst.st_size <= RP_MAX_FILE;
    const time_t now = time(NULL);
    rp_txt_n = 0;
    rp_txt[0] = 0;
    rp_stamp(now, when, sizeof(when));
    rp_add("ps5-fg report - send this zip with your problem report\n");
    rp_add("written: %s UTC (the console's clock)\n", when);
    rp_add("%s", head);
    rp_add("switches on:%s\n", switches_on[0] ? switches_on : " none");
    rp_list_xml();
    rp_add("\nfiles in this bundle (name, bytes, last changed UTC):\n  report.txt (this file)\n");
    int skipped = 0;
    for (int i = 0; i < rp_nfiles; i++)
        if (rp_files[i].pick) {
            rp_stamp(rp_files[i].mtime, when, sizeof(when));
            rp_add("  logs/%s, %lu, %s\n", rp_files[i].name, (unsigned long)rp_files[i].size, when);
        } else
            skipped++;
    if (have_settings) {
        rp_stamp(sst.st_mtime, when, sizeof(when));
        rp_add("  settings.txt, %lu, %s\n", (unsigned long)sst.st_size, when);
    }
    rp_add("left out (the .raw captures and other files that are not .txt are never bundled):%s\n",
           skipped || rp_unscanned ? "" : " nothing");
    int shown = 0;
    for (int i = 0; i < rp_nfiles && shown < RP_SKIP_SHOWN; i++)
        if (!rp_files[i].pick) {
            rp_add("  %s, %lu bytes: %s\n", rp_files[i].name, (unsigned long)rp_files[i].size, rp_files[i].why);
            shown++;
        }
    if (skipped > shown || rp_unscanned)
        rp_add("  and %d more\n", skipped - shown + rp_unscanned);
    if (!have_settings)
        rp_add("  settings.txt: not there\n");
    snprintf(p, sizeof(p), "%s/ps5-fg-loader-prev.txt", RP_LOGS);
    rp_tail(p, "ps5-fg-loader-prev.txt (the loader log of the session before)");
    snprintf(p, sizeof(p), "%s/ps5-worker.txt", RP_LOGS);
    rp_tail(p, "ps5-worker.txt (the module's log)");

    rp_zn = 0;
    rp_zoff = 0;
    const int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        out("report: could not make %s (errno %d): no bundle this time\n", tmp, errno);
        return;
    }
    int bad = rp_zip_add(fd, "report.txt", (const uint8_t *)rp_txt, (uint32_t)rp_txt_n, now);
    int unread = 0;
    for (int i = 0; i < rp_nfiles && !bad; i++) {
        if (!rp_files[i].pick)
            continue;
        uint32_t len = 0;
        char name[128];
        snprintf(p, sizeof(p), "%s/%s", RP_LOGS, rp_files[i].name);
        snprintf(name, sizeof(name), "logs/%s", rp_files[i].name);
        /* what the file held when it was listed, at most: a log still being written does not grow the bundle */
        uint8_t *data = rp_slurp(p, (size_t)rp_files[i].size, &len);
        if (!data) {
            unread++;
            continue;
        }
        bad = rp_zip_add(fd, name, data, len, rp_files[i].mtime);
        free(data);
    }
    if (!bad && have_settings) {
        uint32_t len = 0;
        uint8_t *data = rp_slurp(settings, (size_t)sst.st_size, &len);
        if (data) {
            bad = rp_zip_add(fd, "settings.txt", data, len, sst.st_mtime);
            free(data);
        } else
            unread++;
    }
    if (!bad)
        bad = rp_zip_end(fd);
    if (close(fd) != 0)
        bad = -1;
    if (bad) {
        out("report: could not write %s (errno %d): no new bundle, the last one stays\n", tmp, errno);
        (void)unlink(tmp);
        return;
    }
    /* the new one is complete: the last one becomes the one older copy, then the new one takes its name */
    if (rename(zip, prev) != 0 && errno != ENOENT)
        out("report: could not keep the last bundle as %s (errno %d)\n", prev, errno);
    if (rename(tmp, zip) != 0) {
        out("report: could not name the new bundle %s (errno %d)\n", zip, errno);
        (void)unlink(tmp);
        return;
    }
    out("report: %s written - %d file(s), %lu KiB%s%s: the one file to send with a problem report\n", zip, rp_zn,
        (unsigned long)(rp_zoff >> 10), skipped || rp_unscanned ? ", some logs left out (named in its report.txt)" : "",
        unread ? ", some could not be read" : "");
}
