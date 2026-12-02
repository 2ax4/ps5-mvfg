import sys
E, OUT = sys.argv[1], sys.argv[2]
data = open(E, 'rb').read()
BASE = 0x400000                      # patch address = ELF vaddr + 0x400000 (text file offset = vaddr + 0x4000)
def orig(addr, n):
    va = addr - BASE
    if va < 0x8f692dc: off = va + 0x4000                     # text
    elif 0xa3f0000 <= va < 0xa3f0000 + 0x7ee4b6: off = va - 0xa3f0000 + 0xa3f4000   # data
    elif 0x8f692dc <= va and va + n <= 0x8f6a000: return bytes(n)   # the text's zero-filled last page (not in the file)
    else: raise SystemExit(f"{addr:#x} not file-backed")
    return data[off:off + n]
# (address, original bytes, new bytes) — originals are checked against this eboot
fps = [(0x045ec831, "c5fa110567ec9b06", "9090909090909090"),   # vmovss xmm0 -> frame-time limit (init path)
       (0x04373ef3, "c5fa1105a575c306", "9090909090909090"),   # vmovss xmm0 -> frame-time limit (settings path)
       (0x0afab4a0, "8988083d",         "3ec3ae39")]           # limit 1/30 s -> 1/3000 s
def flip(rate):  # sceVideoOutSetFlipRate(handle, interval-1) -> (handle, rate) at all three call sites
    r = f"{rate:02x}000000"
    return [(0x048a3300, "89de4531f683ee01410f42f6",   "be" + r + "4531f6" + "90909090"),
            (0x0891c8a8, "89de4531f683ee01410f42f6",   "be" + r + "4531f6" + "90909090"),
            (0x08922321, "4489f64531ff83ee01410f42f7", "be" + r + "4531ff" + "9090909090")]
# the PSSR availability check's PLT stub -> "xor eax,eax; ret": what the 13.00 backport writes (found from its
# fingerprint with native/tools/fp_solve.c). The game then uses the fallback upscaler the frame generation reads.
pssr_off = [(0x09367550, "ff250a", "31c0c3")]
# base PS5: the game reserves its GPU memory as ONE 6236 MiB (0x185c00000) direct-memory block, and the size is an
# imm64 at exactly 10 places, all comparing it with one "used" counter (going over budget only raises a soft per-frame
# flag). A base PS5 has ~76 MiB left after it - too little for the frame generation's 4 display buffers and memory -
# so the block is made 1 GiB smaller at all 10 places. Measured on a base PS5, 11.40 (docs/base-ps5-11.40).
arena_sites = [0x0107a3e1, 0x0107a627, 0x0188f3b7, 0x068a230e, 0x06ba2cf2,
               0x08880de4, 0x088811d7, 0x089443a4, 0x08f032ec, 0x08f03968]
arena_minus_1g = [(a, "0000c08501000000", "0000c04501000000") for a in arena_sites]
# the game's own FPS counter (persistent_assets/fps_counter): three checks of one launch-parameter flag skipped, and
# its FPS/CPU reader fixed - the release build never turns the frame-start timestamps of its 5-slot ring into
# durations, so the reader takes ring[i] - ring[i-1] (36 bytes at 0x09369480, called from the reader).
fps_counter = [(0x01b51dec, "74", "eb"),
               (0x056f0d8e, "0f8507020000", "909090909090"),
               (0x0564aa50, "0f85a2000000", "909090909090"),
               (0x09369480, "00" * 36, "56488d05c83c04028d710483fe05720383ee05488b0cc8482b0cf04889c8488b0cf25ec3"),
               (0x01b51e92, "488d05b7b28509c1e103488b0401488b0c11", "e8e975810790909090909090909090909090")]
# motion blur off: both reads of the motion-blur setting (mov al,[rax+0x528]) become xor al,al. Blur smears exactly what
# frame generation interpolates. Sites as documented by leomars32012-cyber's FPS unlocker, applied this way by
# LPZ Framegen (Lilpez, GPL-3.0); no code from either project is included.
motion_blur_off = [(0x04467792, "8a8028050000", "30c090909090"),
                   (0x068bbf36, "8a8028050000", "30c090909090")]
# skip the publisher's logo movie at startup: the jump into the movie path is redirected through a check written into
# the int3 padding after it. ZiZc3's patch (VI-Patch / the PS Patch System XML), bytes as published.
skip_intro = [(0x04877f43, "cccccccccccccccccc", "c7470801000000eb0f"),
              (0x04877f50, "e94be8ffffcccccccccccccccccccccc", "817f04a45f0e057502ebe8e940e8ffff")]
# the hang / CE-108255-1 when the game is closed from the PS menu after a save was loaded: one flag byte.
# Eizovoid's patch (the PS Patch System XML), byte as published.
close_fix = [(0x069743b2, "20", "01")]
# dynamic weather: the calendar forecast lookup (CWeatherForecast::GetForecastForDate) becomes "xor eax,eax; ret", so the
# weather follows the game's regional random cycle (rain, clouds, storms) instead of staying sunny. HSgod's weather_fix
# (ps5-fpsunlocker-gta6, GPL-3.0; RVA 0x53bb0f0 + the 0x400000 base); site and bytes as published, no code copied.
weather_fix = [(0x057bb0f0, "554157", "31c0c3")]
variants = [
  ("60 FPS", "Criminal's original. Requires 120 HZ screen and 120 HZ forced on in settings menu of PS Patch System.", "Criminal", fps),
  ("Full refresh (60 Hz: 60 cap, 120 Hz: uncapped)", "Untested. Flip rate 0 instead of 1: caps at the screen refresh. 60 Hz screen = 60 without forcing 120 Hz; 120 HZ forced = no cap below 120, use with VRR (Apply to Unsupported Games). Enable only one the game patch.", "Criminal + flip-rate edit", fps + flip(0)),
  ("PSSR off (frame generation on backports that keep PSSR)", "Makes the game use its non-PSSR upscaler, as the 13.00 backport does: the frame generation reads its motion vectors there. Needed on 11.60 backports that leave the PSSR check alone. Can be combined with one FPS patch.", "ps5-mvfg", pssr_off),
  ("GPU memory -1 GiB (base PS5 frame generation)", "Base PS5: makes the game's single 6236 MiB GPU memory block 1 GiB smaller, so the frame generation's display buffers and memory fit (a base PS5 has ~76 MiB spare, and the game stops at startup without this). Tested on a base PS5, 11.40: plays normally, frame generation runs at stock resolution. Not needed on a PS5 Pro.", "ps5-mvfg", arena_minus_1g),
  ("Built-in FPS counter", "The game's own FPS / CPU / GPU counter at the bottom of the screen, with its FPS and CPU fields fixed. Uses 36 bytes at 0x09369480 in the code's free tail: check other patches you combine it with do not use that range.", "ps5-mvfg", fps_counter),
  ("Motion blur off (cleaner generated frames)", "Turns the game's motion blur off at both places it is read: the blur smears what frame generation interpolates (fewer smeared edges around the player and cars). Sites from leomars32012-cyber's FPS unlocker, as used by LPZ Framegen (Lilpez). Can be combined with the other patches.", "leomars32012-cyber / LPZ Framegen", motion_blur_off),
  ("Locked 40 FPS (120 Hz)", "Untested. Flip rate 2 with 120 HZ forced: every 3rd vblank = even 40 fps. Enable only one the game patch.", "Criminal + flip-rate edit", fps + flip(2)),
  ("Skip intro logos", "Skips the logo movie at startup.", "ZiZc3", skip_intro),
  ("Close game fix", "Fixes the hang and the CE-108255-1 error when you close the game from the PS menu after loading a save.", "Eizovoid", close_fix),
  ("Dynamic weather", "Experimental. Skips the calendar forecast so the weather follows the regional dynamic cycle (rain, clouds, storms) instead of staying sunny.", "HSgod", weather_fix),
]
ok = True
for name, note, author, lines in variants:
    for addr, o, n in lines:
        got = orig(addr, len(o) // 2).hex()
        # a backport's eboot (the only plain ELF most people have) already carries the PSSR stub: for that one patch,
        # the site holding the new bytes counts as a match
        if lines is pssr_off and got == n:
            print(f"note: {name} {addr:#x} already holds {n} (a backport eboot)"); continue
        if got != o or len(o) != len(n): ok = False; print(f"MISMATCH {name} {addr:#x}: eboot {got} expected {o} new {n}")
print("all original bytes match this eboot" if ok else "NOT WRITING")
if not ok: sys.exit(1)
x = ['<?xml version="1.0" encoding="utf-8"?>', '<Patch>', '  <TitleID>', '    <ID>PPSA01547</ID>', '    <ID>PPSA29660</ID>', '    <ID>PPSA38500</ID>', '  </TitleID>']
for name, note, author, lines in variants:
    x.append(f'  <Metadata Title="the game" Name="{name}" Note="{note}" Author="{author}" PatchVer="1.0" AppVer="01.002.001" AppElf="eboot.bin">')
    x.append('    <PatchList>')
    for addr, o, n in lines: x.append(f'      <Line Type="bytes" Address="{addr:#010x}" Value="{n}" />')
    x += ['    </PatchList>', '  </Metadata>']
x.append('</Patch>')
open(OUT, 'w', encoding='utf-8', newline='\n').write('\n'.join(x) + '\n')
print("wrote", OUT)

# optional 3rd argument: the same patches as a C table for the one payload, which applies the ones switched on
# (/data/ps5-fg-patch-<id>, the in-game menu's "Game patches" page) at launch - no PS Patch System needed
if len(sys.argv) > 3:
    ids = {"60 FPS": "fps-unlock", "Full refresh": "fps-full", "PSSR off": "pssr-off", "GPU memory": "gpumem",
           "Built-in FPS": "fpscounter", "Motion blur off": "noblur", "Locked 40": "fps-40",
           "Skip intro": "skipintro", "Close game fix": "closefix", "Dynamic weather": "weather"}
    def pid_of(name):
        return next(v for k, v in ids.items() if name.startswith(k))
    def carr(h):
        return ", ".join(f"0x{h[i:i + 2]}" for i in range(0, len(h), 2))
    h = ["/* generated by patches/make_xml.py - do not edit. The game patches of patches/PPSA38500.xml (app 01.002.001),",
         " * each site with the original bytes it must hold before it is written: the one payload applies the ones",
         " * switched on (/data/ps5-fg-patch-<id>) at launch, with the game stopped (native/one/patches.inc). */",
         "#pragma once", "#include <stdint.h>",
         "struct gp_line { uint32_t addr; uint32_t len; const uint8_t *orig, *patch; }; /* addr: eboot base 0x400000 */",
         "struct gp_patch { const char *id, *name; uint32_t nlines; const struct gp_line *lines; };"]
    for pi, (name, note, author, lines) in enumerate(variants):
        for li, (addr, o, n) in enumerate(lines):
            h.append(f"static const uint8_t gp_o{pi}_{li}[] = {{{carr(o)}}};")
            h.append(f"static const uint8_t gp_n{pi}_{li}[] = {{{carr(n)}}};")
        h.append(f"static const struct gp_line gp_l{pi}[] = {{")
        for li, (addr, o, n) in enumerate(lines):
            h.append(f"    {{{addr:#010x}, {len(o) // 2}, gp_o{pi}_{li}, gp_n{pi}_{li}}},")
        h.append("};")
    h.append("static const struct gp_patch GP_PATCHES[] = {")
    for pi, (name, note, author, lines) in enumerate(variants):
        h.append(f'    {{"{pid_of(name)}", "{name}", {len(lines)}, gp_l{pi}}},')
    h += ["};", f"#define GP_COUNT {len(variants)}"]
    open(sys.argv[3], 'w', encoding='utf-8', newline='\n').write('\n'.join(h) + '\n')
    print("wrote", sys.argv[3])
