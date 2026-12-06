/* menu_themes.h - the menu's styles beyond the classic one (menu_draw.h md_render_classic), included by menu_draw.h:
 * Triangle / Square on the open menu step through them (menu.inc), /data/ps5-fg/switches/menu-style-<slug> keeps the
 * pick. Every style draws the same rows, values, help and footer from the same md_view; only the look differs.
 *   REFINED, TILES, NEON MAX: the classic neon panel polished (a glass body with colour blooms, a glowing title, chips,
 *                             ‹ › on the value being changed) - plain icons, icon tiles, or a solid neon selection
 *   SUNSET:   a synthwave banner (sky, striped sun, neon grid) behind the title, a pink -> orange selection
 *   CYBER:    an angular panel with cut corners and scanlines, a colour-split title, slanted tags, [ values ]
 *   CLEAN:    quiet glass like the console's own menus, labels as written, a white selection bar, ON / OFF switches
 *   LUXE:     black and gold, double gold rim, ornaments
 *   TERMINAL: a green phosphor screen, the selection in inverse video
 *   AURORA:   light frosted glass with colour blooms, dark text
 *   RACING:   carbon fibre, red stripes, slanted type
 * Plain C++ for the console build and menu_preview.cpp alike; no libm. Drawing cost (PC, min of 15, main page): render
 * 3.3 (CLEAN) .. 8.0 ms (SUNSET, NEON MAX) against the classic's 6.8; HDR convert 2.0 .. 4.3 ms against 3.6 - a colour
 * a row inside the panel, gradients and blooms in steps under an 8-bit level, so a row is runs md_convert's cache
 * keeps up with. The frame copy is the same in every style. */
#pragma once

/* ---- shapes ---- */
/* a ring: a circle's outline, th px wide */
static void md_ring(uint16_t *cv, float cx, float cy, float r, float th, md_rgb k, float amul)
{
    int x0 = (int)(cx - r - th - 2), y0 = (int)(cy - r - th - 2), x1 = (int)(cx + r + th + 3), y1 = (int)(cy + r + th + 3);
    md_box(x0, y0, x1, y1);
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
        {
            const float dx = (float)x + 0.5f - cx, dy = (float)y + 0.5f - cy;
            md_over(md_px(cv, x, y), k, md_clip01(th * 0.5f + 0.5f - md_abs(md_sqrt(dx * dx + dy * dy) - r)) * amul);
        }
}
/* a rounded rectangle (a pill when r = hh) whose colour runs k0 -> k1 from its left edge to its right: outer glow
 * (glow_a * e^(-d / glow_r)), fill (fill_a0 at the left -> fill_a1 at the right), stroke (stroke_w px inside the
 * edge) - each optional (0) */
static void md_rrect(uint16_t *cv, float cx, float cy, float hw, float hh, float r, md_rgb k0, md_rgb k1, float glow_a,
                     float glow_r, float fill_a0, float fill_a1, float stroke_a, float stroke_w)
{
    const float m = glow_a > 0.f ? glow_r * 5.f : 2.f, inv = 1.f / (2.f * hw);
    const bool grad = k0.r != k1.r || k0.g != k1.g || k0.b != k1.b, fill = fill_a0 > 0.f || fill_a1 > 0.f;
    int x0 = (int)(cx - hw - m), y0 = (int)(cy - hh - m), x1 = (int)(cx + hw + m + 1), y1 = (int)(cy + hh + m + 1);
    md_box(x0, y0, x1, y1);
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
        {
            const float px = (float)x + 0.5f, d = md_sd_rrect(px, (float)y + 0.5f, cx, cy, hw, hh, r);
            if (d > m)
                continue;
            /* t in 1/128 steps (under an 8-bit level a step): a long gradient is runs, not a colour a px - md_convert
             * works out a colour once a run in HDR */
            const float t = (float)(int)(md_clip01((px - (cx - hw)) * inv) * 128.f) * (1.f / 128.f);
            const md_rgb k = grad ? md_mix(k0, k1, t) : k0;
            uint16_t *c = md_px(cv, x, y);
            if (glow_a > 0.f && d > 0.f)
                md_over(c, k, glow_a * md_exp(-d / glow_r));
            if (fill && d < 0.5f)
                md_over(c, k, md_clip01(0.5f - d) * (fill_a0 + (fill_a1 - fill_a0) * t));
            if (stroke_a > 0.f && d < 1.f)
                md_over(c, k, md_clip01(1.f - md_abs(d + stroke_w) / stroke_w) * stroke_a);
        }
}
/* a rounded rectangle's outline only (a frame inside the panel): the pixels near its edge, not its inside */
static void md_frame(uint16_t *cv, float cx, float cy, float hw, float hh, float r, md_rgb k, float amul, float w)
{
    int x0 = (int)(cx - hw - 3), y0 = (int)(cy - hh - 3), x1 = (int)(cx + hw + 4), y1 = (int)(cy + hh + 4);
    md_box(x0, y0, x1, y1);
    for (int y = y0; y < y1; y++)
    {
        const float py = (float)y + 0.5f;
        const bool band = md_abs(py - cy) > hh - r - 4.f; /* the top and bottom: the whole row */
        for (int x = x0; x < x1; x++)
        {
            if (!band && x > x0 + 8 && x < x1 - 9)
                x = x1 - 9;
            const float d = md_sd_rrect((float)x + 0.5f, py, cx, cy, hw, hh, r);
            md_over(md_px(cv, x, y), k, md_clip01(w * 0.5f + 0.5f - md_abs(d)) * amul);
        }
    }
}
/* an arrow head, ‹ (dir -1) or › (dir 1), centred at (cx, cy): two strokes th px wide, h px from the tip up and down */
static void md_chev(uint16_t *cv, float cx, float cy, float dir, float h, float th, md_rgb k, float amul)
{
    const float tx = cx + dir * h * 0.5f, ax = cx - dir * h * 0.5f;
    int x0 = (int)(cx - h - th - 2), y0 = (int)(cy - h - th - 2), x1 = (int)(cx + h + th + 3), y1 = (int)(cy + h + th + 3);
    md_box(x0, y0, x1, y1);
    const float bx = ax - tx, by = h, bb = bx * bx + by * by; /* the tip -> an arm; the arms mirror each other */
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
        {
            const float px = (float)x + 0.5f - tx, py = md_abs((float)y + 0.5f - cy);
            const float s = md_clip01((px * bx + py * by) / bb), ex = px - bx * s, ey = py - by * s;
            md_over(md_px(cv, x, y), k, md_clip01(th * 0.5f + 0.5f - md_sqrt(ex * ex + ey * ey)) * amul);
        }
}
/* a line segment th px wide */
static void md_seg(uint16_t *cv, float ax, float ay, float bx, float by, float th, md_rgb k, float amul)
{
    int x0 = (int)(md_min(ax, bx) - th - 2), y0 = (int)(md_min(ay, by) - th - 2), x1 = (int)(md_max(ax, bx) + th + 3),
        y1 = (int)(md_max(ay, by) + th + 3);
    md_box(x0, y0, x1, y1);
    const float dx = bx - ax, dy = by - ay, dd = dx * dx + dy * dy;
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
        {
            const float px = (float)x + 0.5f - ax, py = (float)y + 0.5f - ay;
            const float s = dd > 0.f ? md_clip01((px * dx + py * dy) / dd) : 0.f, ex = px - dx * s, ey = py - dy * s;
            md_over(md_px(cv, x, y), k, md_clip01(th * 0.5f + 0.5f - md_sqrt(ex * ex + ey * ey)) * amul);
        }
}
/* a parallelogram leaning right by skew (x per y): fill and stroke */
static void md_para(uint16_t *cv, float cx, float cy, float hw, float hh, float skew, md_rgb k, float fill_a,
                    float stroke_a)
{
    const float m = hh * md_abs(skew) + 3.f;
    int x0 = (int)(cx - hw - m), y0 = (int)(cy - hh - 3), x1 = (int)(cx + hw + m + 1), y1 = (int)(cy + hh + 4);
    md_box(x0, y0, x1, y1);
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
        {
            const float py = (float)y + 0.5f, px = (float)x + 0.5f + (py - cy) * skew;
            const float d = md_sd_rrect(px, py, cx, cy, hw, hh, 0.f) * 0.94f;
            uint16_t *c = md_px(cv, x, y);
            if (fill_a > 0.f)
                md_over(c, k, md_clip01(0.5f - d) * fill_a);
            if (stroke_a > 0.f)
                md_over(c, k, md_clip01(1.f - md_abs(d + 1.f)) * stroke_a);
        }
}
/* a filled triangle pointing left (dir -1) or right (1), h px from its centre line up and down */
static void md_tri(uint16_t *cv, float cx, float cy, float dir, float h, md_rgb k, float amul)
{
    const float w = 1.15f * h, tip = cx + dir * w * 0.5f, n = 1.f / md_sqrt(1.f + (h / w) * (h / w));
    int x0 = (int)(cx - w - 2), y0 = (int)(cy - h - 2), x1 = (int)(cx + w + 3), y1 = (int)(cy + h + 3);
    md_box(x0, y0, x1, y1);
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
        {
            const float u = (tip - ((float)x + 0.5f)) * dir;
            const float d = md_max(u - w, (md_abs((float)y + 0.5f - cy) - h * u / w) * n);
            md_over(md_px(cv, x, y), k, md_clip01(0.5f - d) * amul);
        }
}
/* a diamond (a square on its corner), filled or as an outline th px wide */
static void md_diamond(uint16_t *cv, float cx, float cy, float r, md_rgb k, float amul, float th)
{
    int x0 = (int)(cx - r - th - 2), y0 = (int)(cy - r - th - 2), x1 = (int)(cx + r + th + 3), y1 = (int)(cy + r + th + 3);
    md_box(x0, y0, x1, y1);
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
        {
            const float d = (md_abs((float)x + 0.5f - cx) + md_abs((float)y + 0.5f - cy) - r) * 0.70710678f;
            md_over(md_px(cv, x, y), k,
                    (th > 0.f ? md_clip01(th * 0.5f + 0.5f - md_abs(d)) : md_clip01(0.5f - d)) * amul);
        }
}
/* an ON / OFF switch, its right edge at rx (light: on a light background) */
static void md_toggle(uint16_t *cv, float rx, float cy, bool on, bool greyed, bool light)
{
    const float hw = 36.f, hh = 20.f, cx = rx - hw;
    md_rgb track = on ? md_rgb{10, 132, 255} : light ? md_rgb{190, 194, 206} : md_rgb{70, 74, 92};
    if (greyed)
        track = md_mix(track, md_rgb{58, 60, 72}, 0.65f);
    md_rrect(cv, cx, cy, hw, hh, hh, track, track, on && !greyed ? 0.28f : 0.f, 5.f, 1.f, 1.f, 0.f, 1.f);
    const float kx = on ? cx + hw - hh : cx - hw + hh;
    md_rrect(cv, kx, cy + 1.5f, 16.f, 16.f, 16.f, md_rgb{0, 0, 0}, md_rgb{0, 0, 0}, 0.f, 1.f, 0.30f, 0.30f, 0.f, 1.f);
    md_rrect(cv, kx, cy, 16.f, 16.f, 16.f, MD_WHITE, MD_WHITE, 0.f, 1.f, greyed ? 0.6f : 1.f, greyed ? 0.6f : 1.f, 0.f,
             1.f);
}

/* ---- the title's glow: its coverage at a quarter of the size, blurred, drawn back bilinear (one drawing thread) ---- */
#define MD_TG_W 184
#define MD_TG_H 40
static float g_md_tg[MD_TG_H][MD_TG_W];
static void md_title_glow(uint16_t *cv, float x, float y, const char *s, float sp, md_rgb k, float amul)
{
    const int gx0 = (int)x - 44, gy0 = (int)y - 30;
    memset(g_md_tg, 0, sizeof(g_md_tg));
    float pen = x;
    while (*s)
    {
        const mf_glyph *g = md_glyph(MF_TITLE, md_utf8(s));
        if (!g)
            continue;
        const int ox = (int)(pen + 0.5f) + g->xoff - gx0, oy = (int)(y + 0.5f) + g->yoff - gy0;
        for (int j = 0; j < g->h; j++)
            for (int i = 0; i < g->w; i++)
            {
                const int qx = (ox + i) >> 2, qy = (oy + j) >> 2;
                if (ox + i < 0 || oy + j < 0 || qx >= MD_TG_W || qy >= MD_TG_H)
                    continue;
                const uint32_t n = (uint32_t)(j * g->w + i);
                g_md_tg[qy][qx] += (float)((g_mf_bits[g->off + (n >> 1)] >> ((n & 1u) * 4u)) & 15u) * (1.f / 240.f);
            }
        pen += g->adv + sp;
    }
    /* three 5-tap box passes each way: about a 10 px Gaussian at full size */
    float line[MD_TG_W];
    for (int pass = 0; pass < 3; pass++)
    {
        for (int r = 0; r < MD_TG_H; r++)
        {
            memcpy(line, g_md_tg[r], sizeof(line));
            for (int c = 0; c < MD_TG_W; c++)
            {
                float s5 = 0.f;
                for (int t = c - 2; t <= c + 2; t++)
                    s5 += t >= 0 && t < MD_TG_W ? line[t] : 0.f;
                g_md_tg[r][c] = s5 * 0.2f;
            }
        }
        for (int c = 0; c < MD_TG_W; c++)
        {
            for (int r = 0; r < MD_TG_H; r++)
                line[r] = g_md_tg[r][c];
            for (int r = 0; r < MD_TG_H; r++)
            {
                float s5 = 0.f;
                for (int t = r - 2; t <= r + 2; t++)
                    s5 += t >= 0 && t < MD_TG_H ? line[t] : 0.f;
                g_md_tg[r][c] = s5 * 0.2f;
            }
        }
    }
    for (int py = gy0 < 0 ? 0 : gy0; py < gy0 + MD_TG_H * 4 && py < g_md_ch; py++)
    {
        const float fy = ((float)(py - gy0) + 0.5f) * 0.25f - 0.5f;
        int iy = (int)(fy + 1.f) - 1;
        float wy = fy - (float)iy;
        if (iy < 0)
            iy = 0, wy = 0.f;
        if (iy > MD_TG_H - 2)
            iy = MD_TG_H - 2, wy = 1.f;
        for (int px = gx0 < 0 ? 0 : gx0; px < gx0 + MD_TG_W * 4 && px < g_md_cw; px++)
        {
            const float fx = ((float)(px - gx0) + 0.5f) * 0.25f - 0.5f;
            int ix = (int)(fx + 1.f) - 1;
            float wx = fx - (float)ix;
            if (ix < 0)
                ix = 0, wx = 0.f;
            if (ix > MD_TG_W - 2)
                ix = MD_TG_W - 2, wx = 1.f;
            const float a0 = g_md_tg[iy][ix] + (g_md_tg[iy][ix + 1] - g_md_tg[iy][ix]) * wx;
            const float a1 = g_md_tg[iy + 1][ix] + (g_md_tg[iy + 1][ix + 1] - g_md_tg[iy + 1][ix]) * wx;
            const int q = (int)(md_clip01((a0 + (a1 - a0) * wy) * 2.2f) * amul * 256.f); /* 1/256 steps: runs repeat */
            if (q)
                md_over(md_px(cv, px, py), k, (float)q * (1.f / 256.f));
        }
    }
}
/* a chip: a pill with a tinted fill and rim, an optional dot with a halo, its text (MF_STAT); returns its right edge */
static float md_chip(uint16_t *cv, float x, float cy, const char *s, md_rgb tint, md_rgb text, bool dot)
{
    const float tw = md_text_w(MF_STAT, s, 2.f), w = tw + (dot ? 56.f : 34.f), hh = 20.f;
    md_rrect(cv, x + w / 2.f, cy, w / 2.f, hh, hh, tint, tint, 0.f, 1.f, 0.11f, 0.11f, 0.42f, 0.8f);
    if (dot)
        md_rrect(cv, x + 21.f, cy, 6.f, 6.f, 6.f, tint, tint, 0.55f, 3.f, 1.f, 1.f, 0.f, 1.f);
    md_text(cv, MF_STAT, x + (dot ? 39.f : 17.f), cy - 15.5f, s, text, 2.f);
    return x + w;
}

/* ---- what every style shows ---- */
struct mt_row
{
    const char *label, *val;
    bool action, chev, on, greyed, toggle, tog_on;
};
static bool mt_eq(const char *a, const char *b)
{
    return a && b && !strcmp(a, b);
}
/* a row as shown: its label (in capitals when upper), the value shown, whether it is on / an action / a switch */
static mt_row mt_info(const md_item &it, int vi, char *caps, size_t cap, bool upper)
{
    mt_row r = {};
    r.label = upper ? md_caps(it.label, caps, cap) : it.label;
    r.greyed = it.greyed;
    r.val = "";
    if (!it.nvals)
    {
        r.action = true;
        r.chev = !it.info && strcmp(it.icon, "←") != 0; /* "Back" and information rows have none */
        return r;
    }
    const bool shown_only = vi == it.nvals && vi < MD_MAX_VALS && it.vals[vi] && it.vals[vi][0];
    if (vi < 0 || (vi >= it.nvals && !shown_only))
        vi = 0;
    r.val = it.vals[vi] ? it.vals[vi] : "";
    r.on = !shown_only && !it.greyed && strcmp(r.val, "OFF") != 0 && strcmp(r.val, "UNAVAILABLE") != 0;
    r.toggle = it.nvals == 2 && !shown_only &&
               ((mt_eq(it.vals[0], "OFF") && mt_eq(it.vals[1], "ON")) ||
                (mt_eq(it.vals[0], "ON") && mt_eq(it.vals[1], "OFF")));
    r.tog_on = mt_eq(r.val, "ON");
    return r;
}
static const char *mt_page_caps(int page)
{
    return page == 4 ? "UPSCALING" : page == 3 ? "YOUR XML PATCHES" : page == 2 ? "GAME PATCHES" : page == 1 ? "TUNING" : nullptr;
}
static const char *mt_page_mixed(int page)
{
    return page == 4 ? "Upscaling" : page == 3 ? "Your XML patches" : page == 2 ? "Game patches" : page == 1 ? "Tuning" : nullptr;
}
static const char *mt_help(const md_view &v, const md_item *items, int count)
{
    return (v.sel >= 0 && v.sel < count && items[v.sel].help) ? items[v.sel].help : "";
}
static int mt_help_lines(const char *h)
{
    int lines = 0;
    for (const char *p = h; *p && lines < 2; lines++)
    {
        while (*p && *p != '\n')
            p++;
        if (*p == '\n')
            p++;
    }
    return lines;
}
static void mt_help_text(uint16_t *cv, const char *h, float x, float y, md_rgb k)
{
    for (int line = 0; line < 2 && *h; line++, y += 36.f)
    {
        md_text(cv, MF_HELP, x, y, h, k, 0.f);
        while (*h && *h != '\n')
            h++;
        if (*h == '\n')
            h++;
    }
}
/* an icon centred by its ink */
static void mt_icon(uint16_t *cv, const char *icon, float cx, float cy, md_rgb k)
{
    const char *ip = icon;
    const mf_glyph *g = md_glyph(MF_ICON, md_utf8(ip));
    if (g)
        md_text(cv, MF_ICON, cx - ((float)g->xoff + (float)g->w * 0.5f), cy - ((float)g->yoff + (float)g->h * 0.5f), icon,
                k, 0.f);
}
/* the rows on a page */
static const md_item *mt_items(const md_view &v, int *count)
{
    const md_item *items = md_page_items(v.page, count);
    if (*count > MD_MAX_ITEMS)
        *count = MD_MAX_ITEMS;
    return items;
}
/* a value's pill width, and a long label kept whole on the selected row (V0.10 TEST 2: "Story Mode Weather Fix"): the
 * regular face for it, the pill as narrow as its value needs (minw) */
static float mt_fit_pill(const char *label, bool sel, int *lf, float pw, float minw, float lx, float rx_end)
{
    if (sel && md_text_w(*lf, label, 0.f) > rx_end - pw - 20.f - lx)
    {
        *lf = MF_ROW;
        const float need = md_text_w(MF_ROW, label, 0.f);
        if (need > rx_end - pw - 20.f - lx)
            pw = md_max(minw, rx_end - 20.f - lx - need);
    }
    return pw;
}
/* the footer: credit with the X logo; at the right what Circle does, and before it Triangle's style */
static void mt_footer(uint16_t *cv, const md_view &v, float yf, md_rgb foot, md_rgb name, md_rgb ring, md_rgb hintk,
                      md_rgb tri, bool capsule, md_rgb capk = MD_WHITE)
{
    const float L = MD_L, xl = L + md_text_w(MF_FOOT, "MENU BY", 4.f) + 18.f;
    md_text(cv, MF_FOOT, L, yf, "MENU BY", foot, 4.f);
    md_image(cv, g_mf_xlogo, (int)(xl + 0.5f), (int)yf + 3, name, 1.f);
    md_text(cv, MF_FOOT, xl + MF_XLOGO_BOX + 14, yf, "@SWORD_PDF", name, 3.f);
    const char *hint = v.page ? "BACK" : "CLOSE";
    const float htw = md_text_w(MF_FOOT, hint, 3.f), hcw = htw + 68.f, hx0 = MD_W - L + 6.f - hcw, hcy = yf + 14.f;
    const char *style = MD_THEME_NAMES[v.theme >= 0 && v.theme < MD_THEMES ? v.theme : 0];
    const float sw = md_text_w(MF_FOOT, style, 3.f) + 62.f, sx1 = hx0 - 10.f;
    if (capsule)
    {
        md_rrect(cv, hx0 + hcw / 2.f, hcy, hcw / 2.f, 22.f, 22.f, capk, capk, 0.f, 1.f, 0.06f, 0.06f, 0.24f, 0.8f);
        md_rrect(cv, sx1 - sw / 2.f, hcy, sw / 2.f, 22.f, 22.f, capk, capk, 0.f, 1.f, 0.06f, 0.06f, 0.24f, 0.8f);
    }
    md_ring(cv, hx0 + 27.f, hcy, 9.5f, 2.6f, ring, 1.f);
    md_text(cv, MF_FOOT, hx0 + 50.f, yf, hint, hintk, 3.f);
    md_style_hint(cv, v, sx1, yf, tri, hintk, capk, 0.f);
}

/* ---- panels ---- */
/* a convex panel from transparent: a shadow and a glow outside, the body inside (one colour a row: the inside is
 * one run a row, worked out once), the rim */
template <class SD, class BODY, class RIM>
static void mt_panel(uint16_t *cv, SD sd, BODY body, RIM rim, float rim_w, float rim_a, float glow_a, float glow_r,
                     float shadow_a)
{
    g_md_cw = MD_W, g_md_ch = MD_H;
    for (int y = 0; y < MD_H; y++)
    {
        const float py = (float)y + 0.5f;
        float ba = 0.9f;
        const md_rgb bk = body(y, ba);
        uint16_t in[4] = {0, 0, 0, 0};
        md_over(in, bk, ba);
        uint16_t *const row = md_px(cv, 0, y);
        auto edge = [&](int x) {
            const float px = (float)x + 0.5f, d = sd(px, py);
            if (d < -2.f * rim_w - 2.f)
                return false;
            uint16_t *c = row + 4 * x;
            c[0] = c[1] = c[2] = c[3] = 0;
            if (d > 33.f)
                return true;
            const md_rgb rk = rim(px, py);
            if (d > 0.f) /* gone at the region's edge */
            {
                const float w = 1.f - d / 33.f, w2 = w * w;
                if (shadow_a > 0.f)
                    md_over(c, md_rgb{0, 0, 0}, shadow_a * w2 * w2);
                if (glow_a > 0.f)
                    md_over(c, rk, glow_a * md_exp(-d / glow_r) * w2);
            }
            const float inside = md_clip01(0.5f - d);
            if (inside > 0.f)
                md_over(c, bk, inside * ba);
            md_over(c, rk, md_clip01(1.f - md_abs(d + rim_w) / rim_w) * rim_a);
            return true;
        };
        int x0 = 0;
        while (x0 < MD_W && edge(x0))
            x0++;
        if (x0 == MD_W)
            continue;
        int x1 = MD_W - 1;
        while (x1 > x0 && edge(x1))
            x1--;
        for (int x = x0; x <= x1; x++)
            memcpy(row + 4 * x, in, 8);
    }
}
/* the glass panel: a rounded panel whose body has colour blooms (separable Gaussians, in 1/512 steps sampled every
 * 8 px: runs of 8 or more along a row, under an 8-bit level apart), a shadow and a glow outside, a highlight inside the
 * rim */
struct mt_bloom
{
    float x, y, sx, sy, a;
    md_rgb k;
};
template <class BODY, class RIM>
static void mt_glass(uint16_t *cv, float rad, BODY body, const mt_bloom *bl, int nb, RIM rim, float rim_w, float rim_a,
                     float glow_a, float glow_r, float shadow_a, md_rgb hlk, float hl_a)
{
    g_md_cw = MD_W, g_md_ch = MD_H;
    const float cx = MD_W / 2.f, cy = MD_H / 2.f, hw = MD_W / 2.f - MD_INSET, hh = MD_H / 2.f - MD_INSET;
    static float ax[3][MD_W];
    nb = nb < 3 ? nb : 3;
    for (int b = 0; b < nb; b++)
        for (int x = 0; x < MD_W; x++)
        {
            const float dx = ((float)x + 0.5f - bl[b].x) / bl[b].sx;
            ax[b][x] = bl[b].a * md_exp(-0.5f * dx * dx) * 512.f;
        }
    for (int y = 0; y < MD_H; y++)
    {
        const float py = (float)y + 0.5f;
        float ba = 0.9f;
        const md_rgb bk = body(y, ba);
        float ay[3] = {0.f, 0.f, 0.f};
        bool on[3] = {false, false, false};
        for (int b = 0; b < nb; b++)
        {
            const float dy = (py - bl[b].y) / bl[b].sy;
            ay[b] = md_exp(-0.5f * dy * dy);
            on[b] = ay[b] * bl[b].a * 512.f >= 0.5f;
        }
        const float hl = hl_a * (0.3f + 0.7f * md_clip01(1.f - (py - MD_INSET) / 420.f));
        uint16_t in[4] = {0, 0, 0, 0};
        md_over(in, bk, ba);
        uint16_t *const row = md_px(cv, 0, y);
        auto edge = [&](int x) {
            const float px = (float)x + 0.5f, d = md_sd_rrect(px, py, cx, cy, hw, hh, rad);
            if (d < -5.5f)
                return false;
            uint16_t *c = row + 4 * x;
            c[0] = c[1] = c[2] = c[3] = 0;
            if (d > 33.f)
                return true;
            const md_rgb gr = rim(px, py);
            if (d > 0.f) /* a soft shadow (the panel floats over bright scenes), the glow over it; gone at the edge */
            {
                const float w = 1.f - d / 33.f, w2 = w * w;
                md_over(c, md_rgb{0, 0, 0}, shadow_a * w2 * w2);
                if (glow_a > 0.f)
                    md_over(c, gr, glow_a * md_exp(-d / glow_r) * w2);
            }
            const float inside = md_clip01(0.5f - d);
            if (inside > 0.f)
            {
                md_over(c, bk, inside * ba);
                for (int b = 0; b < nb; b++)
                    if (on[b])
                        md_over(c, bl[b].k, inside * (float)(int)(ax[b][x] * ay[b] + 0.5f) * (1.f / 512.f));
                md_over(c, hlk, md_clip01(1.f - md_abs(d + 4.5f)) * hl);
            }
            md_over(c, gr, md_clip01(1.f - md_abs(d + rim_w) / rim_w) * rim_a);
            return true;
        };
        int x0 = 0;
        while (x0 < MD_W && edge(x0))
            x0++;
        if (x0 == MD_W)
            continue;
        int x1 = MD_W - 1;
        while (x1 > x0 && edge(x1))
            x1--;
        int pq[3] = {-1, -1, -1};
        uint16_t run[4];
        memcpy(run, in, 8);
        for (int x = x0; x <= x1; x++)
        {
            if (((x - x0) & 7) == 0)
            {
                int q[3] = {0, 0, 0};
                for (int b = 0; b < nb; b++)
                    q[b] = on[b] ? (int)(ax[b][x] * ay[b] + 0.5f) : 0;
                if (q[0] != pq[0] || q[1] != pq[1] || q[2] != pq[2])
                {
                    memcpy(run, in, 8);
                    for (int b = 0; b < nb; b++)
                        md_over(run, bl[b].k, (float)q[b] * (1.f / 512.f));
                    pq[0] = q[0], pq[1] = q[1], pq[2] = q[2];
                }
            }
            memcpy(row + 4 * x, run, 8);
        }
    }
}

/* ======== REFINED (style 0), TILES (1), NEON MAX (2): the neon panel polished ======== */
static const md_rgb MD_PINK = {255, 120, 230};
static void md_render_glass(uint16_t *cv, const md_view &v, int style)
{
    const md_rgb BODY0 = {36, 17, 66}, BODY1 = {17, 14, 42}, BODY2 = {8, 15, 31};
    static const mt_bloom BL[2] = {{MD_INSET + 170.f, MD_INSET + 60.f, 330.f, 190.f, 0.17f, MD_MAG},
                                   {MD_W - MD_INSET - 90.f, MD_H - MD_INSET - 70.f, 300.f, 210.f, 0.075f, MD_CYAN}};
    mt_glass(
        cv, MD_RAD,
        [&](int y, float &a) {
            a = 0.9f;
            const float t = ((float)y + 0.5f) / MD_H;
            return t < 0.4f ? md_mix(BODY0, BODY1, t / 0.4f) : md_mix(BODY1, BODY2, (t - 0.4f) / 0.6f);
        },
        BL, 2, [](float px, float py) { return md_grad(px, py); }, style == 2 ? 2.2f : 1.5f, 1.f,
        style == 2 ? 0.62f : 0.44f, style == 2 ? 10.f : 8.f, 0.34f, MD_WHITE, 0.18f);

    /* header: the title on its glow, the page (or the version on a chip) under it, the sparkles */
    const float L = MD_L;
    md_title_glow(cv, L, MD_INSET + 34, "PS5-MVFG", 3.f, md_rgb{255, 60, 200}, 0.55f);
    g_md_vk0 = MD_WHITE, g_md_vk1 = md_rgb{255, 140, 224}, g_md_vy0 = MD_INSET + 54, g_md_vy1 = MD_INSET + 128;
    md_text(cv, MF_TITLE, L, MD_INSET + 34, "PS5-MVFG", MD_WHITE, 3.f, MD_VGRAD);
    {
        const char *pg = mt_page_caps(v.page);
        const char *sub = pg ? pg : "FRAME GEN";
        const float sx0 = L + 2, sy = MD_INSET + 136, sw = md_text_w(MF_SUB, sub, 7.f);
        g_md_hx0 = sx0, g_md_hx1 = sx0 + md_max(sw, 200.f), g_md_hk0 = md_rgb{255, 70, 215};
        g_md_hk1 = md_rgb{176, 120, 255};
        const float se = md_text(cv, MF_SUB, sx0, sy, sub, MD_MAG, 7.f, MD_HGRAD);
        if (!pg)
        {
            const float tw = md_text_w(MF_FOOT, MD_VERSION, 2.f), x = se + 14.f, ccy = sy + 17.f;
            md_rrect(cv, x + (tw + 30.f) / 2.f, ccy, (tw + 30.f) / 2.f, 17.f, 17.f, MD_VIOLET, MD_MAG, 0.f, 1.f, 0.16f,
                     0.16f, 0.75f, 0.8f);
            md_text(cv, MF_FOOT, x + 15.f, ccy - 14.f, MD_VERSION, md_rgb{232, 220, 255}, 2.f);
        }
    }
    const int sx = MD_W - MD_INSET - 150, sy = MD_INSET + 26;
    md_image(cv, g_mf_glow, sx, sy, MD_MAG, 0.9f);
    md_text(cv, MF_SPARK, (float)sx, (float)sy, "✦", MD_PINK, 0.f);
    md_text(cv, MF_ICON, (float)sx + 88.f, (float)sy + 70.f, "✦", md_rgb{140, 220, 255}, 0.f);
    {
        const float ccy = MD_INSET + 211;
        char s[32];
        snprintf(s, sizeof(s), v.real_fps >= 0 ? "%d REAL" : "-- REAL", v.real_fps);
        float x = md_chip(cv, L - 4.f, ccy, s, MD_CYAN, md_rgb{210, 242, 252}, true) + 12.f;
        snprintf(s, sizeof(s), v.gen_fps >= 0 ? "%d GEN" : "-- GEN", v.gen_fps);
        x = md_chip(cv, x, ccy, s, MD_MAG, md_rgb{252, 214, 242}, true) + 12.f;
        if (v.hdr)
            md_chip(cv, x, ccy, "HDR 10-BIT", md_rgb{255, 196, 96}, md_rgb{255, 230, 190}, false);
        else
            md_chip(cv, x, ccy, "SDR 8-BIT", md_rgb{150, 158, 190}, md_rgb{186, 192, 216}, false);
    }
    md_hline(cv, MD_INSET + 246, 1.2f, L - 14, MD_W - L + 14, MD_WHITE, 0.8f, true, 160.f);

    /* the rows (nine fit at 69 px a row, eight at 78, seven at 88, six at 98) */
    int count = 0;
    const md_item *items = mt_items(v, &count);
    const float Y0 = MD_INSET + 262, row_h = count > 8 ? 69.f : count > 7 ? 78.f : count > 6 ? 88.f : (float)MD_ROW_H;
    const float rx_end = MD_W - L + 6, lx = L + 82, tcx = style == 1 ? L + 30 : L + 24;
    for (int i = 0; i < count; i++)
    {
        const md_item &it = items[i];
        const float ry = Y0 + (float)i * row_h, rc = ry + row_h / 2.f;
        const bool sel = i == v.sel;
        char caps[128], cut[128];
        const mt_row r = mt_info(it, v.vals[i], caps, sizeof(caps), true);
        if (sel && style == 1) /* a gradient card, magenta -> violet, its accent at the left */
        {
            const float chw = MD_W / 2.f - MD_INSET - 14, chh = row_h / 2.f - 6;
            md_rrect(cv, MD_W / 2.f, rc, chw, chh, 20.f, MD_MAG, MD_VIOLET, 0.30f, 8.f, 0.30f, 0.08f, 0.95f, 0.9f);
            md_rrect(cv, MD_W / 2.f - chw + 11.f, rc, 3.f, chh - 15.f, 3.f, MD_PINK, MD_PINK, 0.7f, 4.f, 1.f, 1.f, 0.f,
                     1.f);
        }
        else if (sel && style == 0) /* the glowing magenta capsule, its fill fading to violet */
        {
            const float chw = MD_W / 2.f - MD_INSET - 22, chh = row_h / 2.f - 8;
            md_rrect(cv, MD_W / 2.f, rc, chw, chh, chh, MD_MAG, MD_VIOLET, 0.45f, 8.f, 0.26f, 0.10f, 1.f, 1.f);
        }
        else if (sel) /* a solid neon capsule */
        {
            const float chw = MD_W / 2.f - MD_INSET - 22, chh = row_h / 2.f - 8;
            md_rrect(cv, MD_W / 2.f, rc, chw, chh, chh, MD_MAG, MD_VIOLET, 0.55f, 10.f, 0.88f, 0.80f, 0.f, 1.f);
            md_frame(cv, MD_W / 2.f, rc, chw - 1.f, chh - 1.f, chh - 1.f, MD_WHITE, 0.35f, 1.2f);
        }
        else if (i < count - 1 && i + 1 != v.sel) /* separators, from the label on */
            md_hline(cv, ry + row_h, 0.8f, lx, rx_end, MD_WHITE, 0.065f, false);
        md_rgb ic = i % 2 == 0 ? md_rgb{120, 200, 255} : md_rgb{200, 140, 255};
        if (r.greyed)
            ic = md_mix(ic, md_rgb{120, 126, 150}, 0.7f);
        if (style == 1) /* the icon on its tile */
        {
            if (sel)
                md_rrect(cv, tcx, rc, 30.f, 30.f, 16.f, MD_MAG, MD_VIOLET, 0.40f, 6.f, 1.f, 1.f, 0.f, 1.f);
            else
                md_rrect(cv, tcx, rc, 30.f, 30.f, 16.f, ic, ic, 0.f, 1.f, 0.12f, 0.12f, 0.34f, 0.8f);
        }
        mt_icon(cv, it.icon, tcx, rc, !sel ? ic : style == 0 ? MD_PINK : MD_WHITE);
        int lf = sel ? MF_ROWB : MF_ROW;
        const md_rgb lc = r.greyed ? md_rgb{112, 118, 142} : sel ? MD_WHITE : md_rgb{218, 222, 238};
        const float ly = rc - 24.f; /* the capitals centred on the row */
        if (r.action)
        {
            md_text(cv, lf, lx, ly, md_fit(lf, r.label, rx_end - (r.chev ? 56.f : 0.f) - lx, cut, sizeof(cut)), lc, 0.f);
            if (r.chev) /* on a disc when selected (TILES) */
            {
                const float ccx = rx_end - 22.f;
                if (sel && style == 1)
                    md_rrect(cv, ccx, rc, 22.f, 22.f, 22.f, MD_WHITE, MD_WHITE, 0.f, 1.f, 0.14f, 0.14f, 0.5f, 0.8f);
                md_chev(cv, ccx + 1.f, rc, 1.f, 9.f, 3.2f, sel ? MD_WHITE : md_rgb{176, 182, 210}, 1.f);
            }
            continue;
        }
        const float tw = md_text_w(MF_PILL, r.val, 2.f);
        /* the selected pill holds its arrows: room for them at both ends */
        float pw = (float)(int)md_max(tw + (sel ? 96.f : 56.f), sel ? 176.f : 132.f);
        pw = (float)(int)mt_fit_pill(r.label, sel, &lf, pw, tw + 80.f, lx, rx_end);
        const float pcx = rx_end - pw / 2.f, phh = 25.f;
        md_text(cv, lf, lx, ly, md_fit(lf, r.label, rx_end - pw - 20.f - lx, cut, sizeof(cut)), lc, 0.f);
        md_rgb tc;
        if (sel && style == 2) /* on the solid capsule: a white pill, its value in magenta */
        {
            if (r.on)
                md_rrect(cv, pcx, rc, pw / 2.f, phh, phh, MD_WHITE, MD_WHITE, 0.30f, 6.f, 0.96f, 0.96f, 0.f, 1.f);
            else
                md_rrect(cv, pcx, rc, pw / 2.f, phh, phh, MD_WHITE, MD_WHITE, 0.f, 1.f, 0.12f, 0.12f, 0.85f, 0.9f);
            const md_rgb ak = r.on ? md_rgb{190, 30, 160} : MD_WHITE;
            md_chev(cv, pcx - pw / 2.f + 22.f, rc, -1.f, 8.f, 2.8f, ak, 0.9f);
            md_chev(cv, pcx + pw / 2.f - 22.f, rc, 1.f, 8.f, 2.8f, ak, 0.9f);
            tc = r.on ? md_rgb{170, 20, 150} : MD_WHITE;
        }
        else if (sel) /* solid magenta -> violet when on, a magenta rim when off; the arrows: left / right changes it */
        {
            if (r.on)
                md_rrect(cv, pcx, rc, pw / 2.f, phh, phh, MD_MAG, MD_VIOLET, 0.40f, 7.f, 0.92f, 0.92f, 0.f, 1.f);
            else
                md_rrect(cv, pcx, rc, pw / 2.f, phh, phh, MD_MAG, MD_VIOLET, 0.f, 1.f, 0.20f, 0.20f, 0.95f, 0.9f);
            const md_rgb ak = r.on ? MD_WHITE : md_rgb{236, 200, 240};
            md_chev(cv, pcx - pw / 2.f + 22.f, rc, -1.f, 8.f, 2.8f, ak, 0.9f);
            md_chev(cv, pcx + pw / 2.f - 22.f, rc, 1.f, 8.f, 2.8f, ak, 0.9f);
            tc = r.on ? MD_WHITE : md_rgb{214, 200, 228};
        }
        else if (style == 2 && r.on) /* ON: a solid cyan pill, dark text */
        {
            md_rrect(cv, pcx, rc, pw / 2.f, phh, phh, MD_CYAN, md_rgb{90, 170, 255}, 0.30f, 7.f, 0.92f, 0.92f, 0.f, 1.f);
            tc = md_rgb{8, 22, 44};
        }
        else
        {
            const md_rgb col = r.on ? MD_CYAN : md_rgb{138, 144, 168};
            md_rrect(cv, pcx, rc, pw / 2.f, phh, phh, col, col, r.on ? 0.24f : 0.f, 6.f, r.on ? 0.13f : 0.05f,
                     r.on ? 0.13f : 0.05f, r.on ? 0.9f : 0.42f, 0.8f);
            tc = r.on ? md_rgb{226, 250, 255} : md_rgb{150, 156, 182};
        }
        md_text(cv, MF_PILL, pcx - tw / 2.f, rc - 17.f, r.val, tc, 2.f);
    }
    /* help (up to two lines) on its card */
    const char *h = mt_help(v, items, count);
    const float y0 = Y0 + (float)count * row_h + 26.f;
    const int lines = mt_help_lines(h);
    if (lines)
    {
        const float top = y0 - 14.f, bot = y0 + 36.f * (float)(lines - 1) + 44.f;
        md_rrect(cv, MD_W / 2.f, (top + bot) / 2.f, MD_W / 2.f - 62.f, (bot - top) / 2.f, 16.f, MD_CYAN, MD_CYAN, 0.f,
                 1.f, 0.045f, 0.045f, 0.24f, 0.8f);
    }
    mt_help_text(cv, h, L, y0, md_rgb{180, 188, 214});
    mt_footer(cv, v, MD_H - MD_INSET - 62, md_rgb{125, 132, 163}, md_rgb{196, 202, 226}, md_rgb{255, 102, 140},
              md_rgb{205, 211, 232}, md_rgb{90, 226, 190}, true);
}

/* ======== SUNSET: a synthwave banner (sky, striped sun, neon grid) behind the title ======== */
static void mt_sunset_banner(uint16_t *cv, float bx0, float by0, float bx1, float by1, float br, float hy, float sx,
                             float sr)
{
    const float cx = (bx0 + bx1) / 2.f, cy = (by0 + by1) / 2.f, hw = (bx1 - bx0) / 2.f, hh = (by1 - by0) / 2.f;
    const float scy = hy - 0.30f * sr; /* the sun sits on the horizon */
    const float gr = sr + 110.f;       /* its glow's reach */
    const md_rgb S0 = {34, 10, 78}, S1 = {112, 26, 138}, S2 = {232, 66, 140}, S3 = {255, 146, 86};
    for (int y = (int)by0; y < (int)by1 + 1; y++)
    {
        const float py = (float)y + 0.5f;
        md_rgb base;
        if (py < hy)
        {
            const float t = md_clip01((py - by0) / (hy - by0));
            base = t < 0.55f ? md_mix(S0, S1, t / 0.55f) : t < 0.86f ? md_mix(S1, S2, (t - 0.55f) / 0.31f)
                                                                     : md_mix(S2, S3, (t - 0.86f) / 0.14f);
        }
        else
            base = md_mix(md_rgb{30, 8, 52}, md_rgb{12, 5, 28}, md_clip01((py - hy) / (by1 - hy)));
        /* the panel under the banner is one colour a row: the plain sky is one colour a row too */
        uint16_t plain[4];
        memcpy(plain, md_px(cv, (int)cx, y), 8);
        md_over(plain, base, 0.96f);
        const bool corner_row = py < by0 + br + 1.f || py > by1 - br - 1.f;
        const float sdy = py - scy;
        const bool sun_row = py < hy && md_abs(sdy) < gr;
        /* below the horizon: the lines across are a row's, the lines to the vanishing point x / dy apart */
        const float dy = py - hy, fade0 = md_clip01(dy / 16.f), gdy = dy * 1.15f, ginv = dy > 0.f ? 1.f / gdy : 0.f;
        const float hz = dy > 0.f ? 300.f / dy : 0.f, dh = md_abs(hz - (float)(int)(hz + 0.5f));
        const float hline = md_clip01(1.6f - dh * dy * dy / 300.f);
        for (int x = (int)bx0; x < (int)bx1 + 1; x++)
        {
            const float px = (float)x + 0.5f;
            uint16_t *c = md_px(cv, x, y);
            const bool corner = corner_row && (px < bx0 + br + 1.f || px > bx1 - br - 1.f);
            const bool edge = px < bx0 + 1.f || px > bx1 - 1.f || py < by0 + 1.f || py > by1 - 1.f;
            const float sdx = px - sx;
            const bool sun = sun_row && md_abs(sdx) < gr;
            if (!corner && !edge && !sun)
            {
                memcpy(c, plain, 8);
                if (py < hy)
                    continue;
                const float u = (px - cx) * ginv, du = md_abs(u - (float)(int)(u + (u < 0.f ? -0.5f : 0.5f)));
                const float ga = md_max(md_clip01(1.6f - du * gdy), hline) * 0.9f * fade0;
                if (ga > 0.f)
                    md_over(c, md_rgb{255, 70, 190}, ga);
                continue;
            }
            float cov = 1.f;
            if (corner || edge)
            {
                cov = md_clip01(0.5f - md_sd_rrect(px, py, cx, cy, hw, hh, br));
                if (cov <= 0.f)
                    continue;
            }
            if (cov >= 1.f)
                memcpy(c, plain, 8);
            else
                md_over(c, base, cov * 0.96f);
            if (py < hy)
            {
                const float dist = md_sqrt(sdx * sdx + sdy * sdy);
                if (dist > sr - 1.f && dist < gr) /* its glow */
                    md_over(c, md_rgb{255, 90, 150},
                            cov * 0.55f * md_exp(-(dist - sr) / 38.f) * md_clip01(dist - sr + 1.f) *
                                md_clip01((gr - dist) / 30.f));
                if (dist < sr + 1.f)
                {
                    const float t = md_clip01((py - (scy - sr)) / (hy - (scy - sr)));
                    const md_rgb sk = t < 0.5f ? md_mix(md_rgb{255, 236, 120}, md_rgb{255, 150, 70}, t / 0.5f)
                                               : md_mix(md_rgb{255, 150, 70}, md_rgb{255, 60, 140}, (t - 0.5f) / 0.5f);
                    float a = md_clip01(sr + 0.5f - dist);
                    const float s = py - (scy - 0.30f * sr); /* the stripes, wider downwards */
                    if (s > 0.f)
                    {
                        const float period = 14.f, f = s - (float)(int)(s / period) * period;
                        if (f > period - (1.5f + s * 0.075f))
                            a = 0.f;
                    }
                    md_over(c, sk, a * cov);
                }
            }
            else
            {
                /* the grid: lines to the vanishing point, and across, closer together towards the horizon */
                const float u = (px - cx) * ginv, du = md_abs(u - (float)(int)(u + (u < 0.f ? -0.5f : 0.5f)));
                const float ga = md_max(md_clip01(1.6f - du * gdy), hline) * 0.9f * fade0 * cov;
                if (ga > 0.f)
                    md_over(c, md_rgb{255, 70, 190}, ga);
            }
        }
    }
    md_hline(cv, hy, 1.6f, bx0 + 2.f, bx1 - 2.f, md_rgb{255, 120, 200}, 1.f, false, 120.f); /* the horizon */
    md_hline(cv, hy, 7.f, bx0 + 2.f, bx1 - 2.f, md_rgb{255, 60, 170}, 0.35f, false, 160.f);
}
static void md_render_sunset(uint16_t *cv, const md_view &v)
{
    const float x0 = MD_INSET, y0 = MD_INSET, x1 = MD_W - MD_INSET, y1 = MD_H - MD_INSET;
    const float pcx = (x0 + x1) / 2.f, pcy = (y0 + y1) / 2.f, phw = (x1 - x0) / 2.f, phh = (y1 - y0) / 2.f;
    mt_panel(
        cv, [&](float px, float py) { return md_sd_rrect(px, py, pcx, pcy, phw, phh, 38.f); },
        [&](int y, float &a) {
            a = 0.92f;
            return md_mix(md_rgb{40, 14, 54}, md_rgb{16, 8, 30}, (float)y / MD_H);
        },
        [&](float px, float py) {
            const float t = md_clip01(px / MD_W * 0.5f + py / MD_H * 0.5f);
            return t < 0.5f ? md_mix(md_rgb{255, 150, 60}, md_rgb{255, 60, 170}, t / 0.5f)
                            : md_mix(md_rgb{255, 60, 170}, md_rgb{130, 80, 255}, (t - 0.5f) / 0.5f);
        },
        1.5f, 1.f, 0.44f, 8.f, 0.30f);
    const float L = MD_L, hy = 232.f;
    mt_sunset_banner(cv, 52.f, 52.f, MD_W - 52.f, 322.f, 26.f, hy, 812.f, 100.f);
    md_title_glow(cv, L, 58.f, "PS5-MVFG", 3.f, md_rgb{40, 0, 50}, 0.75f); /* a dark halo against the sky */
    g_md_vk0 = MD_WHITE, g_md_vk1 = md_rgb{255, 200, 236}, g_md_vy0 = 78.f, g_md_vy1 = 146.f;
    md_text(cv, MF_TITLE, L, 58.f, "PS5-MVFG", MD_WHITE, 3.f, MD_VGRAD);
    {
        const char *pg = mt_page_caps(v.page);
        const float sy = 158.f;
        const float se = md_text(cv, MF_SUB, L + 2, sy, pg ? pg : "FRAME GEN", md_rgb{255, 236, 170}, 7.f);
        if (!pg)
        {
            const float tw = md_text_w(MF_FOOT, MD_VERSION, 2.f), x = se + 14.f, ccy = sy + 17.f;
            md_rrect(cv, x + (tw + 30.f) / 2.f, ccy, (tw + 30.f) / 2.f, 17.f, 17.f, md_rgb{20, 4, 30}, md_rgb{20, 4, 30},
                     0.f, 1.f, 0.55f, 0.55f, 0.f, 1.f);
            md_rrect(cv, x + (tw + 30.f) / 2.f, ccy, (tw + 30.f) / 2.f, 17.f, 17.f, md_rgb{255, 200, 120},
                     md_rgb{255, 110, 180}, 0.f, 1.f, 0.f, 0.f, 0.9f, 0.8f);
            md_text(cv, MF_FOOT, x + 15.f, ccy - 14.f, MD_VERSION, md_rgb{255, 230, 200}, 2.f);
        }
    }
    {
        const float ccy = 282.f; /* the chips on the grid, on a dark backing */
        char s[32];
        const auto chip = [&](float x, const char *t, md_rgb tint, md_rgb tk, bool dot) {
            const float w = md_text_w(MF_STAT, t, 2.f) + (dot ? 56.f : 34.f);
            md_rrect(cv, x + w / 2.f, ccy, w / 2.f, 20.f, 20.f, md_rgb{16, 2, 26}, md_rgb{16, 2, 26}, 0.f, 1.f, 0.6f,
                     0.6f, 0.f, 1.f);
            return md_chip(cv, x, ccy, t, tint, tk, dot) + 12.f;
        };
        snprintf(s, sizeof(s), v.real_fps >= 0 ? "%d REAL" : "-- REAL", v.real_fps);
        float x = chip(L - 4.f, s, md_rgb{60, 235, 220}, md_rgb{210, 255, 248}, true);
        snprintf(s, sizeof(s), v.gen_fps >= 0 ? "%d GEN" : "-- GEN", v.gen_fps);
        x = chip(x, s, md_rgb{255, 90, 180}, md_rgb{255, 220, 240}, true);
        chip(x, v.hdr ? "HDR 10-BIT" : "SDR 8-BIT", md_rgb{255, 200, 120}, md_rgb{255, 232, 200}, false);
    }
    int count = 0;
    const md_item *items = mt_items(v, &count);
    const float row_h = count > 8 ? 65.f : count > 7 ? 74.f : count > 6 ? 84.f : 94.f, Y0 = 338.f;
    const float rx_end = MD_W - L + 6, lx = L + 74, icx = L + 22;
    for (int i = 0; i < count; i++)
    {
        const md_item &it = items[i];
        const float ry = Y0 + (float)i * row_h, rc = ry + row_h / 2.f;
        const bool sel = i == v.sel;
        char caps[128], cut[128];
        const mt_row r = mt_info(it, v.vals[i], caps, sizeof(caps), true);
        if (sel) /* the sunset bar */
            md_rrect(cv, MD_W / 2.f, rc, MD_W / 2.f - 50.f, row_h / 2.f - 6.f, 18.f, md_rgb{232, 44, 140},
                     md_rgb{255, 126, 58}, 0.34f, 9.f, 0.90f, 0.90f, 0.f, 1.f);
        else if (i < count - 1 && i + 1 != v.sel)
            md_hline(cv, ry + row_h, 0.8f, lx, rx_end, md_rgb{255, 180, 220}, 0.07f, false);
        const md_rgb ic = r.greyed ? md_rgb{120, 100, 130} : i % 2 ? md_rgb{90, 230, 220} : md_rgb{255, 120, 190};
        mt_icon(cv, it.icon, icx, rc, sel ? MD_WHITE : ic);
        int lf = sel ? MF_ROWB : MF_ROW;
        const md_rgb lc = r.greyed ? md_rgb{126, 108, 134} : sel ? MD_WHITE : md_rgb{244, 230, 240};
        if (r.action)
        {
            md_text(cv, lf, lx, rc - 24.f, md_fit(lf, r.label, rx_end - 56.f - lx, cut, sizeof(cut)), lc, 0.f);
            if (r.chev)
                md_chev(cv, rx_end - 20.f, rc, 1.f, 9.f, 3.2f, sel ? MD_WHITE : md_rgb{255, 170, 210}, 1.f);
            continue;
        }
        const float tw = md_text_w(MF_PILL, r.val, 2.f);
        float pw = md_max(tw + (sel ? 96.f : 56.f), sel ? 176.f : 132.f);
        pw = mt_fit_pill(r.label, sel, &lf, pw, tw + 80.f, lx, rx_end);
        const float pcx2 = rx_end - pw / 2.f;
        md_text(cv, lf, lx, rc - 24.f, md_fit(lf, r.label, rx_end - pw - 20.f - lx, cut, sizeof(cut)), lc, 0.f);
        md_rgb tc;
        if (sel)
        {
            md_rrect(cv, pcx2, rc, pw / 2.f, 25.f, 25.f, md_rgb{30, 0, 30}, md_rgb{30, 0, 30}, 0.f, 1.f, 0.38f, 0.38f,
                     0.f, 1.f);
            md_rrect(cv, pcx2, rc, pw / 2.f, 25.f, 25.f, MD_WHITE, MD_WHITE, 0.f, 1.f, 0.f, 0.f, 0.55f, 0.9f);
            md_chev(cv, pcx2 - pw / 2.f + 22.f, rc, -1.f, 8.f, 2.8f, MD_WHITE, 0.9f);
            md_chev(cv, pcx2 + pw / 2.f - 22.f, rc, 1.f, 8.f, 2.8f, MD_WHITE, 0.9f);
            tc = MD_WHITE;
        }
        else
        {
            const md_rgb col = r.on ? md_rgb{60, 235, 220} : md_rgb{150, 132, 160};
            md_rrect(cv, pcx2, rc, pw / 2.f, 25.f, 25.f, col, col, r.on ? 0.24f : 0.f, 6.f, r.on ? 0.13f : 0.05f,
                     r.on ? 0.13f : 0.05f, r.on ? 0.9f : 0.42f, 0.8f);
            tc = r.on ? md_rgb{220, 255, 250} : md_rgb{168, 152, 176};
        }
        md_text(cv, MF_PILL, pcx2 - tw / 2.f, rc - 17.f, r.val, tc, 2.f);
    }
    const char *h = mt_help(v, items, count);
    const float hy0 = Y0 + (float)count * row_h + 26.f;
    const int lines = mt_help_lines(h);
    if (lines)
    {
        const float top = hy0 - 14.f, bot = hy0 + 36.f * (float)(lines - 1) + 44.f;
        md_rrect(cv, MD_W / 2.f, (top + bot) / 2.f, MD_W / 2.f - 62.f, (bot - top) / 2.f, 16.f, md_rgb{255, 130, 160},
                 md_rgb{255, 130, 160}, 0.f, 1.f, 0.045f, 0.045f, 0.24f, 0.8f);
    }
    mt_help_text(cv, h, L, hy0, md_rgb{214, 190, 208});
    mt_footer(cv, v, MD_H - MD_INSET - 62, md_rgb{160, 120, 160}, md_rgb{230, 200, 225}, md_rgb{255, 100, 140},
              md_rgb{240, 215, 232}, md_rgb{90, 230, 220}, true);
}

/* ======== CYBER: an angular panel, cut corners, scanlines, a colour-split title, slanted tags, brackets ======== */
static inline float mt_sd_chamfer(float px, float py, float x0, float y0, float x1, float y1, float c)
{
    const float d = md_sd_rrect(px, py, (x0 + x1) / 2.f, (y0 + y1) / 2.f, (x1 - x0) / 2.f, (y1 - y0) / 2.f, 0.f);
    const float d1 = (x0 + y0 + c - px - py) * 0.70710678f, d2 = (px + py - (x1 + y1 - c)) * 0.70710678f;
    return md_max(d, md_max(d1, d2));
}
static void md_render_cyber(uint16_t *cv, const md_view &v)
{
    const md_rgb CY = {0, 232, 255}, MG = {255, 40, 190}, YE = {255, 226, 40};
    const float x0 = MD_INSET, y0 = MD_INSET, x1 = MD_W - MD_INSET, y1 = MD_H - MD_INSET, C = 54.f;
    mt_panel(
        cv, [&](float px, float py) { return mt_sd_chamfer(px, py, x0, y0, x1, y1, C); },
        [&](int y, float &a) {
            a = 0.91f;
            const md_rgb b = md_mix(md_rgb{7, 12, 20}, md_rgb{3, 6, 12}, (float)y / MD_H);
            return y % 4 == 0 ? md_mix(b, md_rgb{40, 110, 130}, 0.12f) : b; /* scanlines */
        },
        [&](float, float) { return CY; }, 1.2f, 1.f, 0.5f, 7.f, 0.30f);
    /* corner brackets at the square corners, accents along the cuts */
    md_seg(cv, x1 - 70.f, y0 + 2.5f, x1 - 2.5f, y0 + 2.5f, 5.f, MG, 1.f);
    md_seg(cv, x1 - 2.5f, y0 + 2.5f, x1 - 2.5f, y0 + 70.f, 5.f, MG, 1.f);
    md_seg(cv, x0 + 2.5f, y1 - 70.f, x0 + 2.5f, y1 - 2.5f, 5.f, MG, 1.f);
    md_seg(cv, x0 + 2.5f, y1 - 2.5f, x0 + 70.f, y1 - 2.5f, 5.f, MG, 1.f);
    md_seg(cv, x0 + 8.f, y0 + C + 2.f, x0 + C + 2.f, y0 + 8.f, 4.f, MG, 0.9f);
    md_seg(cv, x1 - C - 2.f, y1 - 8.f, x1 - 8.f, y1 - C - 2.f, 4.f, MG, 0.9f);
    const float L = MD_L;
    md_title_glow(cv, L, 62.f, "PS5-MVFG", 3.f, CY, 0.30f); /* the title, split in colour */
    g_md_text_a = 0.85f;
    md_text(cv, MF_TITLE, L - 4.f, 62.f, "PS5-MVFG", MG, 3.f);
    md_text(cv, MF_TITLE, L + 4.f, 62.f, "PS5-MVFG", CY, 3.f);
    g_md_text_a = 1.f;
    md_text(cv, MF_TITLE, L, 62.f, "PS5-MVFG", MD_WHITE, 3.f);
    {
        const char *pg = mt_page_caps(v.page);
        const float sy = 156.f;
        md_para(cv, L + 9.f, sy + 17.f, 6.f, 12.f, 0.35f, MG, 1.f, 0.f);
        const float se = md_text(cv, MF_SUB, L + 28.f, sy, pg ? pg : "FRAME GEN", CY, 7.f);
        if (!pg)
        {
            const float tw = md_text_w(MF_FOOT, MD_VERSION, 2.f), x = se + 16.f, ccy = sy + 17.f;
            md_para(cv, x + (tw + 30.f) / 2.f, ccy, (tw + 30.f) / 2.f, 16.f, 0.35f, YE, 0.95f, 0.f);
            md_text(cv, MF_FOOT, x + 15.f, ccy - 14.f, MD_VERSION, md_rgb{12, 12, 18}, 2.f);
        }
    }
    {
        const float ccy = 222.f;
        char s[32];
        const auto tag = [&](float x, const char *t, md_rgb k, md_rgb tk) {
            const float w = md_text_w(MF_STAT, t, 2.f) + 36.f;
            md_para(cv, x + w / 2.f, ccy, w / 2.f, 18.f, 0.35f, k, 0.13f, 0.9f);
            md_text(cv, MF_STAT, x + 18.f, ccy - 15.5f, t, tk, 2.f);
            return x + w + 16.f;
        };
        snprintf(s, sizeof(s), v.real_fps >= 0 ? "%d REAL" : "-- REAL", v.real_fps);
        float x = tag(L, s, CY, md_rgb{200, 250, 255});
        snprintf(s, sizeof(s), v.gen_fps >= 0 ? "%d GEN" : "-- GEN", v.gen_fps);
        x = tag(x, s, MG, md_rgb{255, 210, 240});
        tag(x, v.hdr ? "HDR 10-BIT" : "SDR 8-BIT", v.hdr ? YE : md_rgb{130, 140, 160},
            v.hdr ? md_rgb{255, 240, 180} : md_rgb{170, 178, 196});
    }
    md_hline(cv, 262.f, 1.f, L - 14.f, MD_W - L + 14.f, CY, 0.35f, false); /* a line, a bright lead, ticks */
    md_hline(cv, 262.f, 2.2f, L - 14.f, L + 110.f, CY, 1.f, false);
    for (int k = 0; k < 4; k++)
        md_seg(cv, MD_W - L + 14.f - (float)k * 12.f, 255.f, MD_W - L + 14.f - (float)k * 12.f, 262.f, 2.f, CY, 0.8f);
    int count = 0;
    const md_item *items = mt_items(v, &count);
    const float row_h = count > 8 ? 69.f : count > 7 ? 78.f : count > 6 ? 88.f : 98.f, Y0 = 280.f;
    const float rx_end = MD_W - L + 6, lx = L + 74, icx = L + 22;
    for (int i = 0; i < count; i++)
    {
        const md_item &it = items[i];
        const float ry = Y0 + (float)i * row_h, rc = ry + row_h / 2.f;
        const bool sel = i == v.sel;
        char caps[128], cut[128];
        const mt_row r = mt_info(it, v.vals[i], caps, sizeof(caps), true);
        if (sel) /* a lit band: fill, edges, a solid notch at the left */
        {
            const float bh = row_h / 2.f - 7.f;
            md_rrect(cv, MD_W / 2.f, rc, MD_W / 2.f - 52.f, bh, 0.f, CY, CY, 0.f, 1.f, 0.10f, 0.03f, 0.f, 1.f);
            md_hline(cv, rc - bh, 1.f, 52.f, MD_W - 52.f, CY, 0.75f, false, 300.f);
            md_hline(cv, rc + bh, 1.f, 52.f, MD_W - 52.f, CY, 0.75f, false, 300.f);
            md_para(cv, 60.f, rc, 5.f, bh, 0.30f, CY, 1.f, 0.f);
        }
        else if (i < count - 1 && i + 1 != v.sel) /* dashes */
            for (float x = lx; x < rx_end - 4.f; x += 12.f)
                md_hline(cv, ry + row_h, 0.8f, x, x + 5.f, CY, 0.16f, false);
        const md_rgb ic = r.greyed ? md_rgb{70, 90, 110} : i % 2 ? MG : CY;
        mt_icon(cv, it.icon, icx, rc, sel ? MD_WHITE : ic);
        int lf = sel ? MF_ROWB : MF_ROW;
        const md_rgb lc = r.greyed ? md_rgb{90, 104, 124} : sel ? MD_WHITE : md_rgb{214, 232, 240};
        if (r.action)
        {
            md_text(cv, lf, lx, rc - 24.f, md_fit(lf, r.label, rx_end - 56.f - lx, cut, sizeof(cut)), lc, 0.f);
            if (r.chev)
                md_tri(cv, rx_end - 16.f, rc, 1.f, 9.f, sel ? CY : md_rgb{90, 140, 160}, 1.f);
            continue;
        }
        const float tw = md_text_w(MF_PILL, r.val, 2.f);
        float bw = md_max(tw + (sel ? 92.f : 50.f), sel ? 170.f : 124.f);
        bw = mt_fit_pill(r.label, sel, &lf, bw, tw + 76.f, lx, rx_end);
        md_text(cv, lf, lx, rc - 24.f, md_fit(lf, r.label, rx_end - bw - 20.f - lx, cut, sizeof(cut)), lc, 0.f);
        const float bx0 = rx_end - bw, bcx = rx_end - bw / 2.f;
        if (sel)
        {
            md_tri(cv, bx0 + 14.f, rc, -1.f, 10.f, CY, 1.f);
            md_tri(cv, rx_end - 14.f, rc, 1.f, 10.f, CY, 1.f);
            md_text(cv, MF_PILL, bcx - tw / 2.f, rc - 17.f, r.val, MD_WHITE, 2.f);
        }
        else
        {
            const md_rgb k = r.on ? CY : md_rgb{110, 120, 140};
            const float a = r.on ? 0.85f : 0.5f;
            md_seg(cv, bx0, rc - 20.f, bx0, rc + 20.f, 2.f, k, a); /* [ value ] */
            md_seg(cv, bx0, rc - 20.f, bx0 + 9.f, rc - 20.f, 2.f, k, a);
            md_seg(cv, bx0, rc + 20.f, bx0 + 9.f, rc + 20.f, 2.f, k, a);
            md_seg(cv, rx_end, rc - 20.f, rx_end, rc + 20.f, 2.f, k, a);
            md_seg(cv, rx_end - 9.f, rc - 20.f, rx_end, rc - 20.f, 2.f, k, a);
            md_seg(cv, rx_end - 9.f, rc + 20.f, rx_end, rc + 20.f, 2.f, k, a);
            if (r.on)
                md_rrect(cv, bcx, rc, bw / 2.f - 6.f, 14.f, 14.f, CY, CY, 0.f, 1.f, 0.10f, 0.10f, 0.f, 1.f);
            md_text(cv, MF_PILL, bcx - tw / 2.f, rc - 17.f, r.val, r.on ? md_rgb{120, 245, 255} : md_rgb{130, 140, 160},
                    2.f);
        }
    }
    const char *h = mt_help(v, items, count);
    const float hy0 = Y0 + (float)count * row_h + 28.f;
    const int lines = mt_help_lines(h);
    if (lines)
    {
        const float top = hy0 - 12.f, bot = hy0 + 36.f * (float)(lines - 1) + 42.f;
        md_rrect(cv, MD_W / 2.f, (top + bot) / 2.f, MD_W / 2.f - 62.f, (bot - top) / 2.f, 0.f, CY, CY, 0.f, 1.f, 0.045f,
                 0.045f, 0.f, 1.f);
        md_para(cv, 66.f, (top + bot) / 2.f, 2.5f, (bot - top) / 2.f, 0.f, MG, 1.f, 0.f);
        md_hline(cv, top, 1.f, 62.f, MD_W - 62.f, CY, 0.35f, false, 200.f);
    }
    mt_help_text(cv, h, L, hy0, md_rgb{160, 190, 205});
    mt_footer(cv, v, MD_H - MD_INSET - 62, md_rgb{90, 120, 140}, md_rgb{170, 210, 225}, md_rgb{255, 60, 110},
              md_rgb{200, 230, 240}, CY, false);
}

/* ======== CLEAN: quiet glass like the console's own menus, labels as written, a white bar, switches ======== */
static void md_render_clean(uint16_t *cv, const md_view &v)
{
    const md_rgb TXT = {238, 240, 246}, DIM = {140, 146, 166}, DARK = {16, 18, 26};
    const float x0 = MD_INSET, y0 = MD_INSET, x1 = MD_W - MD_INSET, y1 = MD_H - MD_INSET;
    const float pcx = (x0 + x1) / 2.f, pcy = (y0 + y1) / 2.f, phw = (x1 - x0) / 2.f, phh = (y1 - y0) / 2.f;
    mt_panel(
        cv, [&](float px, float py) { return md_sd_rrect(px, py, pcx, pcy, phw, phh, 30.f); },
        [&](int y, float &a) {
            a = 0.88f;
            return md_mix(md_rgb{28, 30, 40}, md_rgb{14, 15, 21}, (float)y / MD_H);
        },
        [&](float, float py) { return md_mix(md_rgb{255, 255, 255}, md_rgb{120, 126, 150}, py / MD_H); }, 0.9f, 0.22f,
        0.f, 1.f, 0.42f);
    const float L = MD_L;
    {
        /* the top line: what it is and the version, the status at the right */
        const float yt = 64.f;
        const float e = md_text(cv, MF_FOOT, L, yt, "FRAME GEN", DIM, 4.f);
        md_text(cv, MF_FOOT, e + 10.f, yt, MD_VERSION, md_rgb{96, 102, 122}, 2.f);
        char s1[32], s2[32];
        snprintf(s1, sizeof(s1), v.real_fps >= 0 ? "%d REAL" : "-- REAL", v.real_fps);
        snprintf(s2, sizeof(s2), v.gen_fps >= 0 ? "%d GEN" : "-- GEN", v.gen_fps);
        const char *s3 = v.hdr ? "HDR" : "SDR";
        float x = MD_W - L + 6.f - md_text_w(MF_FOOT, s3, 2.f);
        md_text(cv, MF_FOOT, x, yt, s3, DIM, 2.f);
        x -= 30.f + md_text_w(MF_FOOT, s2, 2.f);
        md_text(cv, MF_FOOT, x, yt, s2, md_rgb{200, 204, 218}, 2.f);
        md_dot(cv, x - 13.f, yt + 14.f, md_rgb{255, 70, 200}, 5.f);
        x -= 30.f + md_text_w(MF_FOOT, s1, 2.f);
        md_text(cv, MF_FOOT, x, yt, s1, md_rgb{200, 204, 218}, 2.f);
        md_dot(cv, x - 13.f, yt + 14.f, md_rgb{60, 220, 255}, 5.f);
        /* the title: "PS5-MVFG > Tuning" */
        const float ty = 104.f;
        const float te = md_text(cv, MF_ROWB, L, ty, "PS5-MVFG", TXT, 0.f);
        const char *pg = mt_page_mixed(v.page);
        if (pg)
        {
            md_chev(cv, te + 22.f, ty + 24.f, 1.f, 9.f, 3.2f, DIM, 1.f);
            md_text(cv, MF_ROW, te + 46.f, ty, pg, DIM, 0.f);
        }
    }
    md_hline(cv, 178.f, 0.8f, 52.f, MD_W - 52.f, MD_WHITE, 0.10f, false);
    int count = 0;
    const md_item *items = mt_items(v, &count);
    const float Y0 = 196.f, row_h = count ? md_min(100.f, (float)(int)(736.f / (float)count)) : 100.f;
    const float rx_end = MD_W - L + 6, lx = L + 70, icx = L + 20;
    for (int i = 0; i < count; i++)
    {
        const md_item &it = items[i];
        const float ry = Y0 + (float)i * row_h, rc = ry + row_h / 2.f;
        const bool sel = i == v.sel;
        char caps[128], cut[128];
        const mt_row r = mt_info(it, v.vals[i], caps, sizeof(caps), false);
        if (sel) /* a white bar with a soft shadow */
        {
            md_rrect(cv, MD_W / 2.f, rc + 4.f, MD_W / 2.f - 50.f, row_h / 2.f - 6.f, 18.f, md_rgb{0, 0, 0},
                     md_rgb{0, 0, 0}, 0.30f, 10.f, 0.f, 0.f, 0.f, 1.f);
            md_rrect(cv, MD_W / 2.f, rc, MD_W / 2.f - 50.f, row_h / 2.f - 6.f, 18.f, MD_WHITE, MD_WHITE, 0.f, 1.f, 0.97f,
                     0.97f, 0.f, 1.f);
        }
        else if (i < count - 1 && i + 1 != v.sel)
            md_hline(cv, ry + row_h, 0.8f, lx, rx_end, MD_WHITE, 0.07f, false);
        mt_icon(cv, it.icon, icx, rc, sel ? md_rgb{40, 44, 60} : r.greyed ? md_rgb{80, 84, 100} : DIM);
        const int lf = sel ? MF_ROWB : MF_ROW;
        const md_rgb lc = sel ? DARK : r.greyed ? md_rgb{100, 104, 120} : TXT;
        if (r.action)
        {
            md_text(cv, lf, lx, rc - 24.f, md_fit(lf, r.label, rx_end - 56.f - lx, cut, sizeof(cut)), lc, 0.f);
            if (r.chev)
                md_chev(cv, rx_end - 16.f, rc, 1.f, 9.f, 3.2f, sel ? DARK : DIM, 1.f);
            continue;
        }
        if (r.toggle)
        {
            md_text(cv, lf, lx, rc - 24.f, md_fit(lf, r.label, rx_end - 100.f - lx, cut, sizeof(cut)), lc, 0.f);
            md_toggle(cv, rx_end, rc, r.tog_on, r.greyed, sel);
            continue;
        }
        const float tw = md_text_w(MF_PILL, r.val, 2.f);
        const float vw = tw + (sel ? 64.f : 0.f);
        md_text(cv, lf, lx, rc - 24.f, md_fit(lf, r.label, rx_end - vw - 28.f - lx, cut, sizeof(cut)), lc, 0.f);
        const float tx = rx_end - (sel ? 32.f : 0.f) - tw;
        if (sel)
        {
            md_chev(cv, tx - 22.f, rc, -1.f, 8.f, 2.8f, md_rgb{70, 76, 96}, 1.f);
            md_chev(cv, rx_end - 10.f, rc, 1.f, 8.f, 2.8f, md_rgb{70, 76, 96}, 1.f);
        }
        const md_rgb tc = sel ? (r.on ? md_rgb{0, 96, 210} : md_rgb{90, 96, 116})
                          : r.greyed ? md_rgb{96, 100, 116}
                          : r.on     ? md_rgb{110, 182, 255}
                                     : md_rgb{128, 134, 154};
        md_text(cv, MF_PILL, tx, rc - 17.f, r.val, tc, 2.f);
    }
    const char *h = mt_help(v, items, count);
    const float hy0 = Y0 + (float)count * row_h + 30.f;
    if (mt_help_lines(h))
        md_hline(cv, hy0 - 16.f, 0.8f, 52.f, MD_W - 52.f, MD_WHITE, 0.10f, false);
    mt_help_text(cv, h, L, hy0, md_rgb{156, 162, 182});
    mt_footer(cv, v, MD_H - MD_INSET - 62, md_rgb{100, 106, 126}, md_rgb{170, 176, 196}, md_rgb{255, 90, 120},
              md_rgb{176, 182, 200}, md_rgb{80, 210, 180}, false);
}

/* ======== LUXE: black and gold, a double gold rim, ornaments, values as gold type ======== */
static void md_render_luxe(uint16_t *cv, const md_view &v)
{
    const md_rgb G0 = {250, 232, 188}, G1 = {190, 142, 64}, GOLD = {224, 188, 118}, TXT = {238, 232, 220},
                 DIM = {150, 142, 128};
    const float x0 = MD_INSET, y0 = MD_INSET, x1 = MD_W - MD_INSET, y1 = MD_H - MD_INSET;
    const float pcx = (x0 + x1) / 2.f, pcy = (y0 + y1) / 2.f, phw = (x1 - x0) / 2.f, phh = (y1 - y0) / 2.f;
    mt_panel(
        cv, [&](float px, float py) { return md_sd_rrect(px, py, pcx, pcy, phw, phh, 22.f); },
        [&](int y, float &a) {
            a = 0.93f;
            return md_mix(md_rgb{18, 16, 13}, md_rgb{6, 6, 6}, (float)y / MD_H);
        },
        [&](float, float py) { return md_mix(G0, G1, md_clip01((py - y0) / (y1 - y0))); }, 1.1f, 0.95f, 0.18f, 10.f,
        0.45f);
    md_frame(cv, pcx, pcy, phw - 10.f, phh - 10.f, 14.f, GOLD, 0.38f, 1.f); /* the inner rim */
    const float L = MD_L;
    md_title_glow(cv, L, 64.f, "PS5-MVFG", 9.f, md_rgb{200, 140, 50}, 0.22f);
    g_md_vk0 = G0, g_md_vk1 = G1, g_md_vy0 = 82.f, g_md_vy1 = 146.f;
    md_text(cv, MF_TITLE, L, 64.f, "PS5-MVFG", G0, 9.f, MD_VGRAD);
    {
        const char *pg = mt_page_caps(v.page);
        const float sy = 160.f;
        const float se = md_text(cv, MF_SUB, L + 2.f, sy, pg ? pg : "FRAME GEN", GOLD, 9.f);
        if (!pg)
        {
            md_diamond(cv, se + 12.f, sy + 17.f, 5.f, GOLD, 1.f, 0.f);
            md_text(cv, MF_SUB, se + 32.f, sy, MD_VERSION, DIM, 5.f);
        }
    }
    {
        /* the status: small type, diamonds between */
        const float yt = 210.f;
        char s[32];
        snprintf(s, sizeof(s), v.real_fps >= 0 ? "%d REAL" : "-- REAL", v.real_fps);
        float x = md_text(cv, MF_FOOT, L + 2.f, yt, s, md_rgb{214, 204, 184}, 4.f);
        md_diamond(cv, x + 14.f, yt + 14.f, 4.f, GOLD, 0.9f, 0.f);
        snprintf(s, sizeof(s), v.gen_fps >= 0 ? "%d GEN" : "-- GEN", v.gen_fps);
        x = md_text(cv, MF_FOOT, x + 30.f, yt, s, md_rgb{214, 204, 184}, 4.f);
        md_diamond(cv, x + 14.f, yt + 14.f, 4.f, GOLD, 0.9f, 0.f);
        md_text(cv, MF_FOOT, x + 30.f, yt, v.hdr ? "HDR 10-BIT" : "SDR 8-BIT", DIM, 4.f);
    }
    /* the ornament: two gold lines fading outwards, a diamond between them */
    md_hline(cv, 256.f, 1.f, L - 14.f, MD_W / 2.f - 22.f, GOLD, 0.8f, false, 220.f);
    md_hline(cv, 256.f, 1.f, MD_W / 2.f + 22.f, MD_W - L + 14.f, GOLD, 0.8f, false, 220.f);
    md_diamond(cv, MD_W / 2.f, 256.f, 7.f, GOLD, 1.f, 0.f);
    md_diamond(cv, MD_W / 2.f, 256.f, 13.f, GOLD, 0.6f, 1.f);
    int count = 0;
    const md_item *items = mt_items(v, &count);
    const float row_h = count > 8 ? 71.f : count > 7 ? 80.f : count > 6 ? 90.f : 98.f, Y0 = 280.f;
    const float rx_end = MD_W - L + 6, lx = L + 74, icx = L + 22;
    for (int i = 0; i < count; i++)
    {
        const md_item &it = items[i];
        const float ry = Y0 + (float)i * row_h, rc = ry + row_h / 2.f;
        const bool sel = i == v.sel;
        char caps[128], cut[128];
        const mt_row r = mt_info(it, v.vals[i], caps, sizeof(caps), true);
        if (sel) /* a gold frame with a faint gold wash, a diamond at its left */
        {
            md_rrect(cv, MD_W / 2.f, rc, MD_W / 2.f - 52.f, row_h / 2.f - 7.f, 10.f, GOLD, GOLD, 0.12f, 8.f, 0.11f,
                     0.03f, 0.85f, 0.8f);
            md_diamond(cv, 52.f, rc, 7.f, G0, 1.f, 0.f);
        }
        else if (i < count - 1 && i + 1 != v.sel)
            md_hline(cv, ry + row_h, 0.8f, lx, rx_end, GOLD, 0.12f, false, 120.f);
        mt_icon(cv, it.icon, icx, rc, sel ? G0 : r.greyed ? md_rgb{96, 86, 70} : md_rgb{196, 162, 104});
        int lf = sel ? MF_ROWB : MF_ROW;
        const md_rgb lc = r.greyed ? md_rgb{110, 104, 94} : sel ? G0 : TXT;
        if (r.action)
        {
            md_text(cv, lf, lx, rc - 24.f, md_fit(lf, r.label, rx_end - 56.f - lx, cut, sizeof(cut)), lc, 2.f);
            if (r.chev)
                md_chev(cv, rx_end - 16.f, rc, 1.f, 9.f, 2.4f, sel ? G0 : GOLD, 1.f);
            continue;
        }
        const float tw = md_text_w(MF_PILL, r.val, 3.f);
        float vw = tw + (sel ? 70.f : 0.f);
        vw = mt_fit_pill(r.label, sel, &lf, vw, tw + 60.f, lx, rx_end);
        md_text(cv, lf, lx, rc - 24.f, md_fit(lf, r.label, rx_end - vw - 24.f - lx, cut, sizeof(cut)), lc, 0.f);
        const float tx = rx_end - (sel ? 30.f : 0.f) - tw;
        if (sel)
        {
            md_chev(cv, tx - 24.f, rc, -1.f, 8.f, 2.4f, G0, 1.f);
            md_chev(cv, rx_end - 10.f, rc, 1.f, 8.f, 2.4f, G0, 1.f);
        }
        const md_rgb tc = sel ? G0 : r.greyed ? md_rgb{104, 98, 88} : r.on ? GOLD : md_rgb{128, 122, 112};
        md_text(cv, MF_PILL, tx, rc - 17.f, r.val, tc, 3.f);
    }
    const char *h = mt_help(v, items, count);
    const float hy0 = Y0 + (float)count * row_h + 30.f;
    if (mt_help_lines(h))
    {
        md_hline(cv, hy0 - 15.f, 0.8f, L - 14.f, MD_W - L + 14.f, GOLD, 0.45f, false, 260.f);
        md_diamond(cv, MD_W / 2.f, hy0 - 15.f, 4.f, GOLD, 0.9f, 0.f);
    }
    mt_help_text(cv, h, L, hy0, md_rgb{180, 172, 156});
    mt_footer(cv, v, MD_H - MD_INSET - 62, md_rgb{140, 128, 108}, md_rgb{206, 190, 160}, md_rgb{224, 96, 92},
              md_rgb{214, 200, 170}, GOLD, false);
}

/* ======== TERMINAL: a green phosphor screen, scanlines, the selection in inverse video ======== */
static void md_render_terminal(uint16_t *cv, const md_view &v)
{
    const md_rgb GREEN = {80, 255, 140}, MID = {60, 205, 110}, DIMG = {34, 128, 72}, INK = {2, 16, 7};
    const float x0 = MD_INSET, y0 = MD_INSET, x1 = MD_W - MD_INSET, y1 = MD_H - MD_INSET;
    const float pcx = (x0 + x1) / 2.f, pcy = (y0 + y1) / 2.f, phw = (x1 - x0) / 2.f, phh = (y1 - y0) / 2.f;
    mt_panel(
        cv, [&](float px, float py) { return md_sd_rrect(px, py, pcx, pcy, phw, phh, 10.f); },
        [&](int y, float &a) {
            a = 0.93f;
            const md_rgb b = md_mix(md_rgb{4, 20, 9}, md_rgb{1, 9, 4}, (float)y / MD_H);
            return y % 3 == 0 ? md_mix(b, md_rgb{0, 0, 0}, 0.55f) : b; /* scanlines */
        },
        [&](float, float) { return GREEN; }, 1.4f, 0.95f, 0.45f, 9.f, 0.30f);
    const float L = MD_L;
    md_title_glow(cv, L, 62.f, "PS5-MVFG", 4.f, GREEN, 0.50f);
    md_text(cv, MF_TITLE, L, 62.f, "PS5-MVFG", md_rgb{170, 255, 196}, 4.f);
    {
        /* > TUNING_ (a prompt and a block cursor); on the main page > FRAME GEN and the version */
        const char *pg = mt_page_caps(v.page);
        const float sy = 158.f;
        md_chev(cv, L + 8.f, sy + 17.f, 1.f, 10.f, 3.4f, GREEN, 1.f);
        float e = md_text(cv, MF_SUB, L + 30.f, sy, pg ? pg : "FRAME GEN", GREEN, 6.f);
        if (!pg)
            e = md_text(cv, MF_SUB, e + 12.f, sy, MD_VERSION, DIMG, 6.f);
        md_rrect(cv, e + 10.f, sy + 17.f, 8.f, 15.f, 0.f, GREEN, GREEN, 0.3f, 4.f, 0.9f, 0.9f, 0.f, 1.f);
    }
    {
        char s[64];
        snprintf(s, sizeof(s), "%s REAL / %s GEN / %s", v.real_fps >= 0 ? "" : "--", v.gen_fps >= 0 ? "" : "--",
                 v.hdr ? "HDR 10-BIT" : "SDR 8-BIT");
        if (v.real_fps >= 0 && v.gen_fps >= 0)
            snprintf(s, sizeof(s), "%d REAL / %d GEN / %s", v.real_fps, v.gen_fps, v.hdr ? "HDR 10-BIT" : "SDR 8-BIT");
        md_text(cv, MF_STAT, L + 2.f, 208.f, s, MID, 3.f);
    }
    for (float x = L - 14.f; x < MD_W - L + 14.f; x += 22.f) /* - - - - */
        md_hline(cv, 258.f, 1.2f, x, md_min(x + 12.f, MD_W - L + 14.f), GREEN, 0.5f, false);
    int count = 0;
    const md_item *items = mt_items(v, &count);
    const float row_h = count > 8 ? 71.f : count > 7 ? 80.f : count > 6 ? 90.f : 98.f, Y0 = 278.f;
    const float rx_end = MD_W - L + 6, lx = L + 74, icx = L + 22;
    for (int i = 0; i < count; i++)
    {
        const md_item &it = items[i];
        const float ry = Y0 + (float)i * row_h, rc = ry + row_h / 2.f;
        const bool sel = i == v.sel;
        char caps[128], cut[128];
        const mt_row r = mt_info(it, v.vals[i], caps, sizeof(caps), true);
        if (sel) /* inverse video */
            md_rrect(cv, MD_W / 2.f, rc, MD_W / 2.f - 50.f, row_h / 2.f - 7.f, 3.f, GREEN, GREEN, 0.25f, 8.f, 0.94f,
                     0.94f, 0.f, 1.f);
        mt_icon(cv, it.icon, icx, rc, sel ? INK : r.greyed ? DIMG : MID);
        int lf = sel ? MF_ROWB : MF_ROW;
        const md_rgb lc = sel ? INK : r.greyed ? DIMG : md_rgb{130, 246, 170};
        if (r.action)
        {
            md_text(cv, lf, lx, rc - 24.f, md_fit(lf, r.label, rx_end - 56.f - lx, cut, sizeof(cut)), lc, 0.f);
            if (r.chev)
                md_chev(cv, rx_end - 16.f, rc, 1.f, 9.f, 3.4f, sel ? INK : GREEN, 1.f);
            continue;
        }
        const float tw = md_text_w(MF_PILL, r.val, 2.f);
        float bw = md_max(tw + (sel ? 84.f : 48.f), sel ? 160.f : 120.f);
        bw = mt_fit_pill(r.label, sel, &lf, bw, tw + 72.f, lx, rx_end);
        md_text(cv, lf, lx, rc - 24.f, md_fit(lf, r.label, rx_end - bw - 20.f - lx, cut, sizeof(cut)), lc, 0.f);
        const float bx0 = rx_end - bw, bcx = rx_end - bw / 2.f;
        if (sel)
        {
            md_tri(cv, bx0 + 14.f, rc, -1.f, 10.f, INK, 1.f);
            md_tri(cv, rx_end - 14.f, rc, 1.f, 10.f, INK, 1.f);
            md_text(cv, MF_PILL, bcx - tw / 2.f, rc - 17.f, r.val, INK, 2.f);
        }
        else
        {
            const md_rgb k = r.on ? GREEN : DIMG;
            md_seg(cv, bx0, rc - 20.f, bx0, rc + 20.f, 2.4f, k, 1.f); /* [ value ] */
            md_seg(cv, bx0, rc - 20.f, bx0 + 8.f, rc - 20.f, 2.4f, k, 1.f);
            md_seg(cv, bx0, rc + 20.f, bx0 + 8.f, rc + 20.f, 2.4f, k, 1.f);
            md_seg(cv, rx_end, rc - 20.f, rx_end, rc + 20.f, 2.4f, k, 1.f);
            md_seg(cv, rx_end - 8.f, rc - 20.f, rx_end, rc - 20.f, 2.4f, k, 1.f);
            md_seg(cv, rx_end - 8.f, rc + 20.f, rx_end, rc + 20.f, 2.4f, k, 1.f);
            md_text(cv, MF_PILL, bcx - tw / 2.f, rc - 17.f, r.val, r.on ? GREEN : DIMG, 2.f);
        }
    }
    const char *h = mt_help(v, items, count);
    const float hy0 = Y0 + (float)count * row_h + 30.f;
    if (mt_help_lines(h))
        md_chev(cv, L - 16.f, hy0 + 15.f, 1.f, 7.f, 2.6f, GREEN, 1.f);
    mt_help_text(cv, h, L, hy0, md_rgb{90, 210, 130});
    mt_footer(cv, v, MD_H - MD_INSET - 62, DIMG, MID, GREEN, MID, GREEN, false);
}

/* ======== AURORA: light frosted glass with colour blooms, dark type ======== */
static void md_render_aurora(uint16_t *cv, const md_view &v)
{
    const md_rgb INK = {26, 30, 48}, SUB = {104, 98, 160}, VIO = {124, 84, 246}, BLU = {40, 132, 246},
                 AQUA = {30, 200, 190};
    static const mt_bloom BL[3] = {{MD_W - 190.f, 80.f, 300.f, 170.f, 0.34f, md_rgb{150, 110, 255}},
                                   {170.f, 70.f, 300.f, 150.f, 0.30f, md_rgb{60, 220, 200}},
                                   {520.f, MD_H - 60.f, 380.f, 160.f, 0.18f, md_rgb{255, 130, 200}}};
    mt_glass(
        cv, 34.f,
        [&](int y, float &a) {
            a = 0.86f;
            return md_mix(md_rgb{247, 248, 253}, md_rgb{226, 230, 243}, ((float)y + 0.5f) / MD_H);
        },
        BL, 3, [](float, float) { return MD_WHITE; }, 1.f, 0.9f, 0.f, 1.f, 0.40f, MD_WHITE, 0.6f);
    const float L = MD_L;
    g_md_hx0 = L, g_md_hx1 = L + 640.f, g_md_hk0 = VIO, g_md_hk1 = BLU;
    md_text(cv, MF_TITLE, L, 64.f, "PS5-MVFG", VIO, 3.f, MD_HGRAD);
    {
        const char *pg = mt_page_caps(v.page);
        const float sy = 160.f;
        const float se = md_text(cv, MF_SUB, L + 2.f, sy, pg ? pg : "FRAME GEN", SUB, 7.f);
        if (!pg)
        {
            const float tw = md_text_w(MF_FOOT, MD_VERSION, 2.f), x = se + 14.f, ccy = sy + 17.f;
            md_rrect(cv, x + (tw + 30.f) / 2.f, ccy, (tw + 30.f) / 2.f, 17.f, 17.f, MD_WHITE, MD_WHITE, 0.f, 1.f, 0.8f,
                     0.8f, 0.f, 1.f);
            md_text(cv, MF_FOOT, x + 15.f, ccy - 14.f, MD_VERSION, SUB, 2.f);
        }
    }
    {
        const float ccy = 226.f;
        char s[32];
        const auto chip = [&](float x, const char *t, md_rgb dot, bool has_dot) {
            const float w = md_text_w(MF_STAT, t, 2.f) + (has_dot ? 56.f : 34.f);
            md_rrect(cv, x + w / 2.f, ccy, w / 2.f, 20.f, 20.f, MD_WHITE, MD_WHITE, 0.f, 1.f, 0.8f, 0.8f, 0.f, 1.f);
            if (has_dot)
                md_rrect(cv, x + 21.f, ccy, 6.f, 6.f, 6.f, dot, dot, 0.35f, 3.f, 1.f, 1.f, 0.f, 1.f);
            md_text(cv, MF_STAT, x + (has_dot ? 39.f : 17.f), ccy - 15.5f, t, md_rgb{60, 66, 92}, 2.f);
            return x + w + 12.f;
        };
        snprintf(s, sizeof(s), v.real_fps >= 0 ? "%d REAL" : "-- REAL", v.real_fps);
        float x = chip(L - 4.f, s, AQUA, true);
        snprintf(s, sizeof(s), v.gen_fps >= 0 ? "%d GEN" : "-- GEN", v.gen_fps);
        x = chip(x, s, VIO, true);
        chip(x, v.hdr ? "HDR 10-BIT" : "SDR 8-BIT", MD_WHITE, false);
    }
    md_hline(cv, 268.f, 1.f, L - 14.f, MD_W - L + 14.f, md_rgb{110, 116, 160}, 0.30f, false, 200.f);
    int count = 0;
    const md_item *items = mt_items(v, &count);
    const float row_h = count > 8 ? 69.f : count > 7 ? 78.f : count > 6 ? 88.f : 98.f, Y0 = 284.f;
    const float rx_end = MD_W - L + 6, lx = L + 74, icx = L + 22;
    for (int i = 0; i < count; i++)
    {
        const md_item &it = items[i];
        const float ry = Y0 + (float)i * row_h, rc = ry + row_h / 2.f;
        const bool sel = i == v.sel;
        char caps[128], cut[128];
        const mt_row r = mt_info(it, v.vals[i], caps, sizeof(caps), true);
        if (sel) /* a white card lifted off the glass */
        {
            md_rrect(cv, MD_W / 2.f, rc + 4.f, MD_W / 2.f - 50.f, row_h / 2.f - 6.f, 18.f, md_rgb{40, 30, 90},
                     md_rgb{40, 30, 90}, 0.16f, 12.f, 0.f, 0.f, 0.f, 1.f);
            md_rrect(cv, MD_W / 2.f, rc, MD_W / 2.f - 50.f, row_h / 2.f - 6.f, 18.f, MD_WHITE, MD_WHITE, 0.f, 1.f, 0.97f,
                     0.97f, 0.f, 1.f);
        }
        else if (i < count - 1 && i + 1 != v.sel)
            md_hline(cv, ry + row_h, 0.8f, lx, rx_end, md_rgb{40, 44, 90}, 0.09f, false);
        const md_rgb ic = r.greyed ? md_rgb{170, 172, 190} : i % 2 ? BLU : VIO;
        mt_icon(cv, it.icon, icx, rc, ic);
        int lf = sel ? MF_ROWB : MF_ROW;
        const md_rgb lc = r.greyed ? md_rgb{150, 154, 172} : sel ? INK : md_rgb{44, 48, 70};
        if (r.action)
        {
            md_text(cv, lf, lx, rc - 24.f, md_fit(lf, r.label, rx_end - 56.f - lx, cut, sizeof(cut)), lc, 0.f);
            if (r.chev)
                md_chev(cv, rx_end - 18.f, rc, 1.f, 9.f, 3.2f, sel ? VIO : md_rgb{140, 144, 170}, 1.f);
            continue;
        }
        const float tw = md_text_w(MF_PILL, r.val, 2.f);
        float pw = md_max(tw + (sel ? 96.f : 56.f), sel ? 176.f : 132.f);
        pw = mt_fit_pill(r.label, sel, &lf, pw, tw + 80.f, lx, rx_end);
        const float pcx = rx_end - pw / 2.f;
        md_text(cv, lf, lx, rc - 24.f, md_fit(lf, r.label, rx_end - pw - 20.f - lx, cut, sizeof(cut)), lc, 0.f);
        md_rgb tc;
        if (sel)
        {
            md_rrect(cv, pcx, rc, pw / 2.f, 25.f, 25.f, VIO, BLU, 0.25f, 6.f, r.on ? 1.f : 0.f, r.on ? 1.f : 0.f,
                     r.on ? 0.f : 0.9f, 1.f);
            const md_rgb ak = r.on ? MD_WHITE : VIO;
            md_chev(cv, pcx - pw / 2.f + 22.f, rc, -1.f, 8.f, 2.8f, ak, 0.95f);
            md_chev(cv, pcx + pw / 2.f - 22.f, rc, 1.f, 8.f, 2.8f, ak, 0.95f);
            tc = r.on ? MD_WHITE : VIO;
        }
        else
        {
            const md_rgb k = r.on ? VIO : md_rgb{120, 126, 150};
            md_rrect(cv, pcx, rc, pw / 2.f, 25.f, 25.f, k, k, 0.f, 1.f, 0.11f, 0.11f, 0.f, 1.f);
            tc = r.on ? md_rgb{96, 60, 220} : md_rgb{120, 126, 150};
        }
        md_text(cv, MF_PILL, pcx - tw / 2.f, rc - 17.f, r.val, tc, 2.f);
    }
    const char *h = mt_help(v, items, count);
    const float hy0 = Y0 + (float)count * row_h + 26.f;
    const int lines = mt_help_lines(h);
    if (lines)
    {
        const float top = hy0 - 14.f, bot = hy0 + 36.f * (float)(lines - 1) + 44.f;
        md_rrect(cv, MD_W / 2.f, (top + bot) / 2.f, MD_W / 2.f - 62.f, (bot - top) / 2.f, 16.f, MD_WHITE, MD_WHITE, 0.f,
                 1.f, 0.55f, 0.55f, 0.f, 1.f);
    }
    mt_help_text(cv, h, L, hy0, md_rgb{80, 86, 112});
    mt_footer(cv, v, MD_H - MD_INSET - 62, md_rgb{130, 136, 160}, md_rgb{80, 86, 112}, md_rgb{230, 60, 90},
              md_rgb{80, 86, 112}, md_rgb{20, 170, 150}, true, md_rgb{110, 116, 150});
}

/* ======== RACING: carbon fibre, red stripes, slanted type ======== */
static void md_render_racing(uint16_t *cv, const md_view &v)
{
    const md_rgb RED = {255, 34, 54}, TXT = {240, 242, 246}, DIM = {140, 144, 156};
    const float x0 = MD_INSET, y0 = MD_INSET, x1 = MD_W - MD_INSET, y1 = MD_H - MD_INSET, CT = 64.f, CB = 26.f;
    /* the panel: its top right and bottom left corners cut */
    const auto sd = [&](float px, float py) {
        const float d = md_sd_rrect(px, py, (x0 + x1) / 2.f, (y0 + y1) / 2.f, (x1 - x0) / 2.f, (y1 - y0) / 2.f, 6.f);
        const float d1 = (px - py - (x1 - y0 - CT)) * 0.70710678f, d2 = (py - px - (y1 - x0 - CB)) * 0.70710678f;
        return md_max(d, md_max(d1, d2));
    };
    mt_panel(
        cv, sd, [&](int, float &a) {
            a = 0.93f;
            return md_rgb{17, 17, 20};
        },
        [&](float, float) { return RED; }, 1.6f, 1.f, 0.40f, 8.f, 0.35f);
    /* the carbon weave: 8 px cells, alternate cells lit from above and from below (runs of 8 repeat) */
    for (int y = (int)y0 + 6; y < (int)y1 - 6; y++)
    {
        const float py = (float)y + 0.5f;
        const int xa = (int)(x0 + 6.f + md_max(0.f, CB - (y1 - py))), xb = (int)(x1 - 6.f - md_max(0.f, CT - (py - y0)));
        const int j = y & 7;
        uint16_t c0[4], c1[4];
        memcpy(c0, md_px(cv, (x0 + x1) / 2, y), 8);
        memcpy(c1, c0, 8);
        md_over(c0, MD_WHITE, 0.012f + 0.006f * (float)j);
        md_over(c1, MD_WHITE, 0.012f + 0.006f * (float)(7 - j));
        for (int x = xa; x < xb; x++)
            memcpy(md_px(cv, x, y), (((x >> 3) + (y >> 3)) & 1) ? c1 : c0, 8);
    }
    /* livery: two red stripes, speed lines */
    md_para(cv, 836.f, 132.f, 18.f, 84.f, 0.55f, RED, 0.95f, 0.f);
    md_para(cv, 884.f, 132.f, 8.f, 84.f, 0.55f, RED, 0.65f, 0.f);
    for (int k = 0; k < 4; k++)
        md_hline(cv, 182.f + (float)k * 12.f, 1.2f, 560.f + (float)k * 40.f, 790.f, MD_WHITE, 0.30f, false, 90.f);
    const float L = MD_L;
    g_md_skew = 0.22f; /* the type slanted from here on */
    md_text(cv, MF_TITLE, L + 5.f, 70.f, "PS5-MVFG", RED, 2.f);
    g_md_vk0 = MD_WHITE, g_md_vk1 = md_rgb{206, 210, 220}, g_md_vy0 = 84.f, g_md_vy1 = 148.f;
    md_text(cv, MF_TITLE, L, 66.f, "PS5-MVFG", MD_WHITE, 2.f, MD_VGRAD);
    {
        const char *pg = mt_page_caps(v.page);
        const float sy = 162.f;
        const float se = md_text(cv, MF_SUB, L + 2.f, sy, pg ? pg : "FRAME GEN", md_rgb{255, 70, 88}, 6.f);
        if (!pg)
        {
            const float tw = md_text_w(MF_FOOT, MD_VERSION, 2.f), x = se + 12.f, ccy = sy + 17.f;
            md_para(cv, x + (tw + 30.f) / 2.f, ccy, (tw + 30.f) / 2.f, 16.f, 0.30f, RED, 0.95f, 0.f);
            md_text(cv, MF_FOOT, x + 15.f, ccy - 14.f, MD_VERSION, MD_WHITE, 2.f);
        }
    }
    {
        const float ccy = 226.f;
        char s[32];
        const auto tag = [&](float x, const char *t, md_rgb k, float fill) {
            const float w = md_text_w(MF_STAT, t, 2.f) + 36.f;
            md_para(cv, x + w / 2.f, ccy, w / 2.f, 18.f, 0.30f, k, fill, 0.9f);
            md_text(cv, MF_STAT, x + 18.f, ccy - 15.5f, t, TXT, 2.f);
            return x + w + 14.f;
        };
        snprintf(s, sizeof(s), v.real_fps >= 0 ? "%d REAL" : "-- REAL", v.real_fps);
        float x = tag(L, s, md_rgb{200, 204, 214}, 0.10f);
        snprintf(s, sizeof(s), v.gen_fps >= 0 ? "%d GEN" : "-- GEN", v.gen_fps);
        x = tag(x, s, RED, 0.22f);
        tag(x, v.hdr ? "HDR 10-BIT" : "SDR 8-BIT", md_rgb{110, 114, 126}, 0.08f);
    }
    md_hline(cv, 266.f, 2.4f, L - 14.f, L + 120.f, RED, 1.f, false);
    md_hline(cv, 266.f, 1.f, L + 132.f, MD_W - L + 14.f, DIM, 0.35f, false, 160.f);
    int count = 0;
    const md_item *items = mt_items(v, &count);
    const float row_h = count > 8 ? 69.f : count > 7 ? 78.f : count > 6 ? 88.f : 98.f, Y0 = 284.f;
    const float rx_end = MD_W - L + 6, lx = L + 74, icx = L + 22;
    for (int i = 0; i < count; i++)
    {
        const md_item &it = items[i];
        const float ry = Y0 + (float)i * row_h, rc = ry + row_h / 2.f;
        const bool sel = i == v.sel;
        char caps[128], cut[128];
        const mt_row r = mt_info(it, v.vals[i], caps, sizeof(caps), true);
        if (sel) /* a slanted red bar, a darker stripe at its left */
        {
            md_para(cv, MD_W / 2.f, rc, MD_W / 2.f - 62.f, row_h / 2.f - 7.f, 0.25f, RED, 0.90f, 0.f);
            md_para(cv, 64.f, rc, 5.f, row_h / 2.f - 7.f, 0.25f, MD_WHITE, 0.9f, 0.f);
        }
        else if (i < count - 1 && i + 1 != v.sel)
            md_hline(cv, ry + row_h, 0.8f, lx, rx_end, MD_WHITE, 0.07f, false);
        g_md_skew = 0.f;
        mt_icon(cv, it.icon, icx, rc, sel ? MD_WHITE : r.greyed ? md_rgb{90, 92, 100} : i % 2 ? md_rgb{200, 204, 214} : md_rgb{255, 80, 96});
        g_md_skew = 0.18f;
        int lf = sel ? MF_ROWB : MF_ROW;
        const md_rgb lc = r.greyed ? md_rgb{104, 106, 116} : sel ? MD_WHITE : TXT;
        if (r.action)
        {
            md_text(cv, lf, lx, rc - 24.f, md_fit(lf, r.label, rx_end - 56.f - lx, cut, sizeof(cut)), lc, 0.f);
            if (r.chev)
                md_chev(cv, rx_end - 16.f, rc, 1.f, 9.f, 3.4f, sel ? MD_WHITE : RED, 1.f);
            continue;
        }
        const float tw = md_text_w(MF_PILL, r.val, 2.f);
        float bw = md_max(tw + (sel ? 88.f : 52.f), sel ? 168.f : 124.f);
        bw = mt_fit_pill(r.label, sel, &lf, bw, tw + 76.f, lx, rx_end);
        md_text(cv, lf, lx, rc - 24.f, md_fit(lf, r.label, rx_end - bw - 20.f - lx, cut, sizeof(cut)), lc, 0.f);
        const float bx0 = rx_end - bw, bcx = rx_end - bw / 2.f;
        if (sel)
        {
            md_tri(cv, bx0 + 16.f, rc, -1.f, 10.f, MD_WHITE, 1.f);
            md_tri(cv, rx_end - 12.f, rc, 1.f, 10.f, MD_WHITE, 1.f);
            md_text(cv, MF_PILL, bcx - tw / 2.f, rc - 17.f, r.val, MD_WHITE, 2.f);
        }
        else
        {
            md_para(cv, bcx, rc, bw / 2.f - 4.f, 22.f, 0.30f, r.on ? RED : DIM, r.on ? 0.18f : 0.f, r.on ? 0.95f : 0.45f);
            md_text(cv, MF_PILL, bcx - tw / 2.f, rc - 17.f, r.val, r.on ? MD_WHITE : DIM, 2.f);
        }
    }
    g_md_skew = 0.f; /* upright again: the help, the footer and every other style */
    const char *h = mt_help(v, items, count);
    const float hy0 = Y0 + (float)count * row_h + 28.f;
    const int lines = mt_help_lines(h);
    if (lines)
        md_para(cv, 68.f, hy0 + 18.f * (float)lines - 2.f, 3.f, 18.f * (float)lines, 0.25f, RED, 1.f, 0.f);
    mt_help_text(cv, h, L, hy0, md_rgb{176, 180, 192});
    mt_footer(cv, v, MD_H - MD_INSET - 62, md_rgb{120, 124, 136}, md_rgb{196, 200, 210}, RED, md_rgb{200, 204, 214},
              md_rgb{220, 224, 232}, true);
}
