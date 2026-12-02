/* xml_patches.h - reads patch files in the PS Patch System's XML format (the format of patches/PPSA38500.xml), for the
 * players' own patches (user_patches.inc). No I/O and no allocation: the caller hands it a file's text, NUL-terminated.
 *   <Patch>
 *     <TitleID><ID>PPSA38500</ID>...</TitleID>
 *     <Metadata Title=".." Name=".." Note=".." Author=".." PatchVer=".." AppVer="01.002.001" AppElf="eboot.bin">
 *       <PatchList><Line Type="bytes" Address="0x045ec831" Value="9090909090909090" />...</PatchList>
 *     </Metadata>
 *   </Patch>
 * An address is the eboot's at its usual base (0x400000), unless the entry says otherwise with an ImageBase attribute
 * (<Metadata ... ImageBase="0x00000000">: its addresses are then relative to that base); xp_entry_line moves every
 * line to the usual base, so the rest of the payload sees one convention. Line types applied: bytes (hex digits, spaces allowed),
 * bytes8 / bytes16 / bytes32 / bytes64 (a number, written little-endian), float32 / float64, utf8 (the text itself).
 * Any other type (mask, mask_jump32, utf16, ...) makes the whole entry "not supported": an entry is applied whole or
 * not at all. Host test: native/one/tests/xml_patches_test.c. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define XP_NAME_MAX 96
#define XP_NOTE_MAX 256
#define XP_SHORT_MAX 32
#define XP_WHY_MAX 80
#define XP_LINE_MAX 4096 /* the bytes one line may write */
#define XP_BASE 0x400000u  /* the base an entry's addresses are relative to when it has no ImageBase */

struct xp_entry {
    char name[XP_NAME_MAX], note[XP_NOTE_MAX], appver[XP_SHORT_MAX], appelf[XP_SHORT_MAX];
    size_t body, body_end; /* the entry's text between <Metadata ...> and </Metadata> (empty when self-closed) */
    uint32_t id;           /* FNV-1a of the name and every line: an edited patch is a new one (switched off again) */
    uint32_t imagebase;    /* its ImageBase attribute, XP_BASE when there is none */
    int nlines, unsupported, bad;
    char why[XP_WHY_MAX]; /* the first problem, in words ("" = none) */
};
struct xp_line {
    char type[16];
    uint32_t addr; /* the eboot at 0x400000: xp_next_line gives it as written, xp_entry_line moved by the ImageBase */
    uint32_t len;
    uint8_t bytes[XP_LINE_MAX];
};
enum { XP_LINE_NONE = 0, XP_LINE_OK = 1, XP_LINE_UNSUPPORTED = 2, XP_LINE_BAD = 3 };

/* ---- text helpers ---- */
static const char *xp_find(const char *s, const char *end, const char *needle) {
    const size_t n = strlen(needle);
    for (; s && s + n <= end; s++)
        if (*s == needle[0] && memcmp(s, needle, n) == 0)
            return s;
    return NULL;
}
static int xp_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}
/* a tag's end ('>'), quotes respected (an attribute's text may hold '>') */
static const char *xp_tag_end(const char *s, const char *end) {
    char q = 0;
    for (; s < end; s++) {
        if (q) {
            if (*s == q)
                q = 0;
        } else if (*s == '"' || *s == '\'')
            q = *s;
        else if (*s == '>')
            return s;
    }
    return NULL;
}
/* the next "<name" that is a whole tag name (followed by a space, '>' or '/') */
static const char *xp_find_tag(const char *s, const char *end, const char *name) {
    const size_t n = strlen(name);
    while ((s = xp_find(s, end, name)) != NULL) {
        const char c = s + n < end ? s[n] : 0;
        if (xp_space(c) || c == '>' || c == '/')
            return s;
        s += n;
    }
    return NULL;
}
/* an attribute's raw text in [tag, tag_end): 1 found (*vs, *ve), 0 not there. Names are matched exactly. */
static int xp_attr_raw(const char *tag, const char *tag_end, const char *name, const char **vs, const char **ve) {
    const size_t n = strlen(name);
    const char *s = tag;
    while (s < tag_end && !xp_space(*s)) /* past "<Name" */
        s++;
    while (s < tag_end) {
        while (s < tag_end && (xp_space(*s) || *s == '/'))
            s++;
        const char *ns = s;
        while (s < tag_end && !xp_space(*s) && *s != '=' && *s != '>' && *s != '/')
            s++;
        const char *ne = s;
        while (s < tag_end && xp_space(*s))
            s++;
        if (s >= tag_end || *s != '=')
            return 0; /* not an attribute list we understand */
        s++;
        while (s < tag_end && xp_space(*s))
            s++;
        if (s >= tag_end || (*s != '"' && *s != '\''))
            return 0;
        const char q = *s++;
        const char *v0 = s;
        while (s < tag_end && *s != q)
            s++;
        if (s >= tag_end)
            return 0;
        if ((size_t)(ne - ns) == n && memcmp(ns, name, n) == 0) {
            *vs = v0, *ve = s;
            return 1;
        }
        s++;
    }
    return 0;
}
/* the text with &amp; &lt; &gt; &quot; &apos; &#N; &#xH; decoded (characters past ASCII as written, byte by byte)
 * into out (NUL-terminated); returns the decoded length, or (size_t)-1 when it does not fit */
static size_t xp_unescape(const char *s, const char *e, char *out, size_t cap) {
    size_t o = 0;
    while (s < e) {
        char c = *s++;
        if (c == '&') {
            const char *semi = s;
            while (semi < e && semi - s < 10 && *semi != ';')
                semi++;
            if (semi < e && *semi == ';') {
                const size_t k = (size_t)(semi - s);
                long cp = -1;
                if (k == 3 && memcmp(s, "amp", 3) == 0)
                    cp = '&';
                else if (k == 2 && memcmp(s, "lt", 2) == 0)
                    cp = '<';
                else if (k == 2 && memcmp(s, "gt", 2) == 0)
                    cp = '>';
                else if (k == 4 && memcmp(s, "quot", 4) == 0)
                    cp = '"';
                else if (k == 4 && memcmp(s, "apos", 4) == 0)
                    cp = '\'';
                else if (k >= 2 && s[0] == '#') {
                    char num[12];
                    memcpy(num, s + 1, k - 1);
                    num[k - 1] = 0;
                    char *ep = NULL;
                    cp = (num[0] == 'x' || num[0] == 'X') ? strtol(num + 1, &ep, 16) : strtol(num, &ep, 10);
                    if (!ep || *ep)
                        cp = -1;
                    else if (cp < 1 || cp > 0x7f)
                        cp = '?'; /* past ASCII: not written as UTF-8 here */
                }
                if (cp >= 0) {
                    c = (char)cp;
                    s = semi + 1;
                }
            }
        }
        if (o + 1 >= cap)
            return (size_t)-1;
        out[o++] = c;
    }
    if (cap)
        out[o] = 0;
    return o;
}
/* an attribute, decoded and cut to fit (a missing one is "") */
static void xp_attr_text(const char *tag, const char *tag_end, const char *name, char *out, size_t cap) {
    const char *vs, *ve;
    out[0] = 0;
    if (!xp_attr_raw(tag, tag_end, name, &vs, &ve))
        return;
    while (vs < ve && xp_unescape(vs, ve, out, cap) == (size_t)-1)
        ve--; /* too long: keep what fits */
}

/* ---- the file ---- */
/* 1: the file's <TitleID> list names tid; 0: it lists only other titles; -1: it has no <TitleID> list */
static int xp_title_ok(const char *buf, size_t len, const char *tid) {
    const char *end = buf + len;
    const char *t = xp_find_tag(buf, end, "<TitleID");
    if (!t)
        return -1;
    const char *te = xp_find(t, end, "</TitleID>");
    if (!te)
        te = end;
    for (const char *s = t; (s = xp_find_tag(s, te, "<ID")) != NULL;) {
        const char *v = xp_tag_end(s, te);
        if (!v)
            break;
        v++;
        const char *ve = xp_find(v, te, "</ID>");
        if (!ve)
            break;
        while (v < ve && xp_space(*v))
            v++;
        while (ve > v && xp_space(ve[-1]))
            ve--;
        if ((size_t)(ve - v) == strlen(tid) && memcmp(v, tid, (size_t)(ve - v)) == 0)
            return 1;
        s = ve;
    }
    return 0;
}

static uint32_t xp_fnv(uint32_t h, const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * 16777619u;
    return h;
}
static int xp_hex(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}
/* a number in [s, e) with nothing else but spaces around it: 0x.. hex, else decimal (a leading '-' allowed) */
static int xp_number(const char *s, const char *e, uint64_t *v) {
    char tmp[40];
    while (s < e && xp_space(*s))
        s++;
    while (e > s && xp_space(e[-1]))
        e--;
    if (s >= e || (size_t)(e - s) >= sizeof(tmp))
        return 0;
    memcpy(tmp, s, (size_t)(e - s));
    tmp[e - s] = 0;
    char *ep = NULL;
    if (tmp[0] == '-')
        *v = (uint64_t)strtoll(tmp, &ep, 0);
    else
        *v = (uint64_t)strtoull(tmp, &ep, 0);
    return ep && *ep == 0;
}

/* the next <Line> in [*pos, end): XP_LINE_OK (l filled), XP_LINE_UNSUPPORTED / XP_LINE_BAD (l->type and why filled),
 * XP_LINE_NONE (no more). *pos moves past it. */
static int xp_next_line(const char *buf, size_t end, size_t *pos, struct xp_line *l, char *why, size_t why_cap) {
    const char *e = buf + end;
    const char *t = xp_find_tag(buf + *pos, e, "<Line");
    if (!t)
        return XP_LINE_NONE;
    const char *te = xp_tag_end(t, e);
    if (!te) {
        *pos = end;
        snprintf(why, why_cap, "a <Line> tag is not closed");
        return XP_LINE_BAD;
    }
    *pos = (size_t)(te + 1 - buf);
    memset(l->type, 0, sizeof(l->type));
    l->addr = 0, l->len = 0;
    const char *ts, *tse, *as, *ase, *vs, *vse;
    if (!xp_attr_raw(t, te, "Type", &ts, &tse) || !xp_attr_raw(t, te, "Address", &as, &ase) ||
        !xp_attr_raw(t, te, "Value", &vs, &vse)) {
        snprintf(why, why_cap, "a line without Type, Address or Value");
        return XP_LINE_BAD;
    }
    const size_t tl = (size_t)(tse - ts) < sizeof(l->type) - 1 ? (size_t)(tse - ts) : sizeof(l->type) - 1;
    memcpy(l->type, ts, tl);
    uint64_t a = 0;
    if (!xp_number(as, ase, &a) || a > 0xffffffffull) {
        snprintf(why, why_cap, "a line's address is not a number");
        return XP_LINE_BAD;
    }
    l->addr = (uint32_t)a;
    if (strcasecmp(l->type, "bytes") == 0) {
        int hi = -1;
        for (const char *s = vs; s < vse; s++) {
            if (xp_space(*s))
                continue;
            if (s + 1 < vse && s[0] == '0' && (s[1] == 'x' || s[1] == 'X') && l->len == 0 && hi < 0) {
                s++; /* an optional 0x in front */
                continue;
            }
            const int d = xp_hex(*s);
            if (d < 0) {
                snprintf(why, why_cap, "a bytes line's value is not hex");
                return XP_LINE_BAD;
            }
            if (hi < 0)
                hi = d;
            else {
                if (l->len >= XP_LINE_MAX) {
                    snprintf(why, why_cap, "a line longer than %d bytes", XP_LINE_MAX);
                    return XP_LINE_BAD;
                }
                l->bytes[l->len++] = (uint8_t)(hi << 4 | d);
                hi = -1;
            }
        }
        if (hi >= 0 || l->len == 0) {
            snprintf(why, why_cap, "a bytes line with an odd or empty value");
            return XP_LINE_BAD;
        }
        return XP_LINE_OK;
    }
    if (strncasecmp(l->type, "bytes", 5) == 0) {
        const int bits = atoi(l->type + 5);
        uint64_t v = 0;
        if (bits != 8 && bits != 16 && bits != 32 && bits != 64) {
            snprintf(why, why_cap, "line type %s", l->type);
            return XP_LINE_UNSUPPORTED;
        }
        if (!xp_number(vs, vse, &v)) {
            snprintf(why, why_cap, "a %s line's value is not a number", l->type);
            return XP_LINE_BAD;
        }
        l->len = (uint32_t)bits / 8u;
        for (uint32_t i = 0; i < l->len; i++)
            l->bytes[i] = (uint8_t)(v >> (8 * i));
        return XP_LINE_OK;
    }
    if (strcasecmp(l->type, "float32") == 0 || strcasecmp(l->type, "float64") == 0) {
        char tmp[64];
        const char *s = vs, *se = vse;
        while (s < se && xp_space(*s))
            s++;
        while (se > s && xp_space(se[-1]))
            se--;
        if (s >= se || (size_t)(se - s) >= sizeof(tmp)) {
            snprintf(why, why_cap, "a %s line's value is not a number", l->type);
            return XP_LINE_BAD;
        }
        memcpy(tmp, s, (size_t)(se - s));
        tmp[se - s] = 0;
        char *ep = NULL;
        const double d = strtod(tmp, &ep);
        if (!ep || *ep) {
            snprintf(why, why_cap, "a %s line's value is not a number", l->type);
            return XP_LINE_BAD;
        }
        if (l->type[5] == '3') {
            const float f = (float)d;
            memcpy(l->bytes, &f, 4);
            l->len = 4;
        } else {
            memcpy(l->bytes, &d, 8);
            l->len = 8;
        }
        return XP_LINE_OK;
    }
    if (strcasecmp(l->type, "utf8") == 0) {
        char *dst = (char *)l->bytes;
        const size_t n = xp_unescape(vs, vse, dst, XP_LINE_MAX); /* room for its NUL: up to XP_LINE_MAX - 1 */
        if (n == (size_t)-1 || n == 0) {
            snprintf(why, why_cap, "a utf8 line that is empty or too long");
            return XP_LINE_BAD;
        }
        l->len = (uint32_t)n; /* the text without a terminator, as written */
        return XP_LINE_OK;
    }
    snprintf(why, why_cap, "line type %s", l->type);
    return XP_LINE_UNSUPPORTED;
}

/* the next line of entry e from *pos, as xp_next_line, with its address moved from e's ImageBase to the usual base
 * (XP_BASE). A line that does not fit there (below the ImageBase, or past 4 GiB) is bad. With no ImageBase, or
 * ImageBase 0x400000, the address stays as written. */
static int xp_entry_line(const struct xp_entry *e, const char *buf, size_t *pos, struct xp_line *l, char *why,
                         size_t why_cap) {
    const int r = xp_next_line(buf, e->body_end, pos, l, why, why_cap);
    if ((r != XP_LINE_OK && r != XP_LINE_UNSUPPORTED) || e->imagebase == XP_BASE)
        return r;
    const uint64_t a = (uint64_t)l->addr + XP_BASE;
    if (l->addr < e->imagebase || a - e->imagebase > 0xffffffffull) {
        snprintf(why, why_cap, "a line's address %#x is below its ImageBase %#x", l->addr, e->imagebase);
        return XP_LINE_BAD;
    }
    l->addr = (uint32_t)(a - e->imagebase);
    return r;
}

/* the next <Metadata> entry from *pos: 1 (e filled, *pos past it), 0 none left. Lines are checked (and hashed into
 * e->id, at the usual base: an entry without ImageBase keeps the id it always had) here; xp_entry_line on
 * [e->body, e->body_end) gives them again for the writes. */
static int xp_next_entry(const char *buf, size_t len, size_t *pos, struct xp_entry *e) {
    static struct xp_line l; /* 4 KiB: not on the stack */
    const char *end = buf + len;
    const char *t = xp_find_tag(buf + *pos, end, "<Metadata");
    if (!t)
        return 0;
    memset(e, 0, sizeof(*e));
    const char *te = xp_tag_end(t, end);
    if (!te) {
        *pos = len;
        snprintf(e->why, sizeof(e->why), "a <Metadata> tag is not closed");
        e->bad = 1;
        return 1;
    }
    xp_attr_text(t, te, "Name", e->name, sizeof(e->name));
    xp_attr_text(t, te, "Note", e->note, sizeof(e->note));
    xp_attr_text(t, te, "AppVer", e->appver, sizeof(e->appver));
    xp_attr_text(t, te, "AppElf", e->appelf, sizeof(e->appelf));
    if (!e->name[0])
        snprintf(e->name, sizeof(e->name), "(no name)");
    e->imagebase = XP_BASE;
    {
        const char *bs, *bse;
        uint64_t v = 0;
        if (xp_attr_raw(t, te, "ImageBase", &bs, &bse)) {
            if (xp_number(bs, bse, &v) && v <= 0xffffffffull)
                e->imagebase = (uint32_t)v;
            else {
                snprintf(e->why, sizeof(e->why), "its ImageBase is not a number");
                e->bad = 1;
            }
        }
    }
    e->body = e->body_end = (size_t)(te + 1 - buf);
    if (te[-1] != '/') { /* not self-closed: up to </Metadata> */
        const char *close = xp_find(te + 1, end, "</Metadata>");
        const char *next = xp_find_tag(te + 1, end, "<Metadata");
        if (!close || (next && next < close)) {
            snprintf(e->why, sizeof(e->why), "no </Metadata> for this entry");
            e->bad = 1;
            e->body_end = (size_t)((next ? next : end) - buf);
            *pos = e->body_end;
        } else {
            e->body_end = (size_t)(close - buf);
            *pos = (size_t)(close + 11 - buf);
        }
    } else
        *pos = e->body;
    uint32_t h = xp_fnv(2166136261u, e->name, strlen(e->name) + 1);
    size_t lp = e->body;
    for (;;) {
        char why[XP_WHY_MAX] = "";
        const int r = xp_entry_line(e, buf, &lp, &l, why, sizeof(why));
        if (r == XP_LINE_NONE)
            break;
        e->nlines++;
        h = xp_fnv(h, l.type, strlen(l.type) + 1);
        h = xp_fnv(h, &l.addr, 4);
        if (r == XP_LINE_OK) {
            h = xp_fnv(h, &l.len, 4);
            h = xp_fnv(h, l.bytes, l.len);
        } else {
            if (r == XP_LINE_UNSUPPORTED)
                e->unsupported++;
            else
                e->bad++;
            if (!e->why[0])
                snprintf(e->why, sizeof(e->why), "%s", why);
        }
    }
    e->id = h;
    return 1;
}
