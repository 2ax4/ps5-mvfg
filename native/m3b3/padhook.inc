/* padhook.inc - remote camera control for unattended testing.
 * Included by loop_label_inline.inc before menu.inc; polled with the live switches.
 *
 * OFF unless the folder /data/ps5-fg-testpad exists when the module starts. With it, the menu's pad hook (menu.inc,
 * menu_pad_hook) hands every controller state the game reads to pad_apply() below, which, only while a command is
 * active, overwrites the sticks or adds buttons in what the game is given. With no command it changes nothing.
 *
 * Commands: a text file /data/ps5-framegen-logs/ps5-fg-pad.txt, read and deleted at the next poll (every 500 ms):
 *   set <rx> <ry> <ms>          hold the right stick at rx, ry (0..255, 128 = centre) for ms milliseconds
 *   sweep <amp> <half_ms> <ms>  rx = 128 + amp, then 128 - amp, switching every half_ms, for ms milliseconds
 *   vsweep <amp> <half_ms> <ms> the same on ry (the camera tilts down, then up): for vertical pans, which a held
 *                               tilt cannot give - the camera reaches its limit in under half a second
 *   press <hexmask> <ms>        hold buttons (ScePadData bits: d-pad down 0x40, cross 0x4000) for ms milliseconds
 *   move <lx> <ly> <ms>         hold the left stick
 *   trig <l2> <r2> <ms>         hold the triggers (0..255 each: brake / accelerate in a vehicle)
 *   stop                        end the active commands
 * Every command ends by itself (at most 60 s), so a lost connection never leaves the camera turning.
 * /data/ps5-framegen-logs/ps5-worker.txt says what was found and each command taken. */
static volatile bool g_pad_on = false; /* /data/ps5-fg-testpad existed when the module started */
static bool g_pad_tried = false;
static volatile uint64_t g_pad_until = 0, g_pad_start = 0, g_pad_half = 0; /* tsc */
static volatile int g_pad_rx = 128, g_pad_ry = 128, g_pad_amp = 0;       /* amp != 0: sweep */
static volatile int g_pad_vert = 0;                                      /* the sweep is on ry */
static volatile uint64_t g_pad_btn_until = 0, g_pad_move_until = 0;
static volatile uint32_t g_pad_btn = 0;
static volatile int g_pad_lx = 128, g_pad_ly = 128;
static volatile uint64_t g_pad_trig_until = 0;
static volatile int g_pad_l2 = 0, g_pad_r2 = 0;
static uint64_t g_pad_applied = 0;

static void pad_apply(uint8_t *d)
{
    const uint64_t until = g_pad_until, now = tsc();
    if (g_pad_btn_until != 0 && now < g_pad_btn_until)
    {
        uint32_t b;
        memcpy(&b, d, 4);
        b |= g_pad_btn;
        memcpy(d, &b, 4);
    }
    if (g_pad_move_until != 0 && now < g_pad_move_until)
        d[4] = (uint8_t)g_pad_lx, d[5] = (uint8_t)g_pad_ly;
    if (g_pad_trig_until != 0 && now < g_pad_trig_until)
    {
        /* the analog values (ScePadData.analogButtons: l2, r2) and their digital bits (L2 0x100, R2 0x200) */
        uint32_t b;
        memcpy(&b, d, 4);
        d[8] = (uint8_t)g_pad_l2, d[9] = (uint8_t)g_pad_r2;
        b |= (g_pad_l2 > 0 ? 0x100u : 0u) | (g_pad_r2 > 0 ? 0x200u : 0u);
        memcpy(d, &b, 4);
    }
    if (until == 0 || now >= until)
        return;
    int rx = g_pad_rx, ry = g_pad_ry;
    const int amp = g_pad_amp;
    if (amp != 0 && g_pad_half != 0)
    {
        const int s = 128 + ((((now - g_pad_start) / g_pad_half) & 1ull) ? -amp : amp);
        if (g_pad_vert)
            rx = 128, ry = s;
        else
            rx = s;
    }
    d[6] = (uint8_t)(rx < 0 ? 0 : (rx > 255 ? 255 : rx));
    d[7] = (uint8_t)(ry < 0 ? 0 : (ry > 255 ? 255 : ry));
    g_pad_applied++;
}
static void padhook_poll(void)
{
    if (!g_pad_tried)
    {
        struct stat st;
        g_pad_tried = true;
        g_pad_on = stat("/data/ps5-fg-testpad", &st) == 0;
        if (g_pad_on)
            flog("/data/ps5-framegen-logs/ps5-worker.txt", "pad: test commands on (/data/ps5-fg-testpad); commands in /data/ps5-framegen-logs/ps5-fg-pad.txt\n");
    }
    if (!g_pad_on)
        return;
    const int fd = open("/data/ps5-framegen-logs/ps5-fg-pad.txt", O_RDONLY);
    if (fd < 0)
        return;
    char buf[96];
    const ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    (void)unlink("/data/ps5-framegen-logs/ps5-fg-pad.txt");
    if (n <= 0)
        return;
    buf[n] = 0;
    int a = 0, b = 0, c = 0;
    const uint64_t now = tsc();
    const uint64_t ms = (uint64_t)g_tsc_hz / 1000ull;
    if (sscanf(buf, "set %d %d %d", &a, &b, &c) == 3 && a >= 0 && a <= 255 && b >= 0 && b <= 255 && c > 0)
    {
        g_pad_until = 0;
        g_pad_rx = a, g_pad_ry = b, g_pad_amp = 0;
        g_pad_until = now + (uint64_t)(c > 60000 ? 60000 : c) * ms;
    }
    else if ((sscanf(buf, "sweep %d %d %d", &a, &b, &c) == 3 || sscanf(buf, "vsweep %d %d %d", &a, &b, &c) == 3) && a > 0 &&
             a <= 127 && b >= 50 && c > 0)
    {
        g_pad_until = 0;
        g_pad_vert = buf[0] == 'v' ? 1 : 0;
        g_pad_ry = 128, g_pad_amp = a, g_pad_half = (uint64_t)b * ms, g_pad_start = now;
        g_pad_until = now + (uint64_t)(c > 60000 ? 60000 : c) * ms;
    }
    else if (sscanf(buf, "press %x %d", (unsigned *)&a, &b) == 2 && b > 0)
    {
        g_pad_btn_until = 0;
        g_pad_btn = (uint32_t)a;
        g_pad_btn_until = now + (uint64_t)(b > 10000 ? 10000 : b) * ms;
    }
    else if (sscanf(buf, "move %d %d %d", &a, &b, &c) == 3 && a >= 0 && a <= 255 && b >= 0 && b <= 255 && c > 0)
    {
        g_pad_move_until = 0;
        g_pad_lx = a, g_pad_ly = b;
        g_pad_move_until = now + (uint64_t)(c > 60000 ? 60000 : c) * ms;
    }
    else if (sscanf(buf, "trig %d %d %d", &a, &b, &c) == 3 && a >= 0 && a <= 255 && b >= 0 && b <= 255 && c > 0)
    {
        g_pad_trig_until = 0;
        g_pad_l2 = a, g_pad_r2 = b;
        g_pad_trig_until = now + (uint64_t)(c > 60000 ? 60000 : c) * ms;
    }
    else
        g_pad_until = 0, g_pad_btn_until = 0, g_pad_move_until = 0, g_pad_trig_until = 0; /* "stop", or anything not understood */
    flog("/data/ps5-framegen-logs/ps5-worker.txt", "pad: command \"%.40s\" -> %s (overridden %llu)\n", buf,
         (g_pad_until || g_pad_btn_until || g_pad_move_until || g_pad_trig_until) ? "active" : "stopped", (unsigned long long)g_pad_applied);
}
