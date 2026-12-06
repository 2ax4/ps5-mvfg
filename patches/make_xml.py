import sys
E, OUT = sys.argv[1], sys.argv[2]
data = open(E, 'rb').read()
BASE = 0x400000                      # patch address = ELF vaddr + 0x400000 (text file offset = vaddr + 0x4000)
def orig(addr, n):
    va = addr - BASE
    if va < 0x8f692dc: off = va + 0x4000                     # text
    elif 0xa3f0000 <= va < 0xa3f0000 + 0x7ee4b6: off = va - 0xa3f0000 + 0xa3f4000   # data
    elif 0x8f692dc <= va and va + n <= 0x8f6c000: return bytes(n)   # the text's padding up to .rodata (not in the file)
    elif 0x9ec8ec0 <= va and va + n <= 0x9ecc000: return bytes(n)   # the read-only segment's padding (not in the file)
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
# PSSR's internal picture as a fixed fraction of the output: the function at eboot 0x62e6b90 picks PSSR's render size
# (4K output, quality mode 3: 2240x1260; else output x a table's factor). "mov eax, 0.35f; vmovd xmm0, eax; jmp" in
# place of the 4K special case -> 1344x756 at 4K (from the "Native 60 / PSSR %" presets by NBT, Criminal, HSgod, ZiZc3,
# EizoVoid, leomars32012-cyber; _exports/pssr-scale-notes.md)
pssr_35 = [(0x066e6bc5, "4181f870080000751a81f9", "b83333b33ec5f96ec0eb37")]
# the same site at 50 % (owner, 2026-12-05: a lighter step than the game's own size for the city and driving, sharper
# than 35 %): mov eax, 0.5f -> 1920x1080 at 4K. #164 ran 35, 42, 50 and 58 % (25 % crashed). One scale at a time.
pssr_50 = [(0x066e6bc5, "4181f870080000751a81f9", "b80000003fc5f96ec0eb37")]
# PSSR at a reduced input size (bsk, 2026-12-03, PS5 Pro 11.60). The game's PSSR upscaler makes its own sub-pixel
# jitter (Halton 2,3; vtable slot 10, eboot 0x62e69d0) and wraps the frame counter after 32 frames in two places
# ("and ecx,0x1f" at 0x62e6a16 where the sequence is computed, "and eax,0x1f" at 0x62e72fb where the counter is
# stored). 32 phases suit the game's own 1.5x; at 35 % (2.86x) the usual 8 x ratio^2 asks for about 65. With 32, thin
# bright detail (sky and sun behind foliage) breaks into flickering dots and blotches in the real frames. 128 phases:
# both mask bytes 1f -> 7f. Read back on the console: 128 distinct offsets, period 128. Owner's eyes: 64 "way less",
# 128 "even less", never wrapping (ff) worse again.
pssr_jitter = [(0x066e6a18, "1f", "7f"),
               (0x066e72fd, "1f", "7f")]
# and its texture LOD bias: log2(render / output) - 1 with PSSR, -1.58 at the game's own size, -2.51 at 35 % - sharper
# than anything the game ships, on exactly the alpha-tested foliage that sparkles. The "- 1" (an 8-byte vaddss with the
# constant at 0x9c7b0ac) is removed in the set-up (0x62e6359) and in the per-frame apply (0x62e7b1e), which recomputes
# it: -1.51 at 35 %, read back from the game's bias global (0xe392a48).
pssr_lodbias = [(0x066e6359, "c5fa58054b4d9903", "0f1f840000000000"),
                (0x066e7b1e, "c5fa580586359903", "0f1f840000000000")]
# VI-Patch's "PS5 preset on PS5 Pro with PSSR" (Criminal, Raul): 22 places that read the game's "is this a Pro" byte
# (eboot 0xe0e7650) read a zero instead - the game loads the base console's graphics configuration
ps5_preset = [(0x01471014, "3866070d", "c05bc208"),
              (0x02096653, "f90f450c", "81050008"),
              (0x03909c44, "07dabd0a", "8fcf7806"),
              (0x03ce6abd, "8f0b800a", "17013b06"),
              (0x0420fb6b, "e07a2d0a", "6870e805"),
              (0x04371ee0, "6c57170a", "f44cd205"),
              (0x045c5882, "ca1df209", "5213ad05"),
              (0x048a46e3, "692fc409", "f1247f05"),
              (0x0499bcad, "9fb9b409", "27af6f05"),
              (0x0499d560, "eca0b409", "74966f05"),
              (0x067ef6b0, "9b7fcf07", "23758a03"),
              (0x07356c17, "340a1907", "bcffd302"),
              (0x08828de8, "63e8cb05", "ebdd8601"),
              (0x08828e05, "46e8cb05", "cedd8601"),
              (0x08828ec5, "86e7cb05", "0edd8601"),
              (0x08828ee2, "69e7cb05", "f1dc8601"),
              (0x0882a875, "d6cdcb05", "5ec38601"),
              (0x0882a892, "b9cdcb05", "41c38601"),
              (0x0882a956, "f5cccb05", "7dc28601"),
              (0x0882a973, "d8cccb05", "60c28601"),
              (0x0891ca7b, "d0abbc05", "58a17701"),
              (0x08f6eab8, "948b5705", "1c811201")]
# VI-Patch's "PS5 preset with TAA" (Criminal, Raul): the 22 places above and 22 more - every read of the "is this a
# Pro" byte reads a zero, so a Pro runs the base console's configuration with the game's own TAA in place of PSSR.
# For a Pro with PSSR switched off (never together with the PSSR preset: same 22 places). 2026-12-03, bsk: PSSR on a
# Pro flashes where bright sky shows through foliage, TAA does not (PS5 Pro, 11.60).
ps5_preset_taa = [(0x004f3447, "0442ff0d", "8c37ba09"),
                  (0x004f348a, "c141ff0d", "4937ba09"),
                  (0x004f6e24, "2708ff0d", "affdb909"),
                  (0x004f6e73, "d807ff0d", "60fdb909"),
                  (0x004f7014, "3706ff0d", "bffbb909"),
                  (0x004f7055, "f605ff0d", "7efbb909"),
                  (0x004fb9c9, "82bcfe0d", "0ab2b909"),
                  (0x00756285, "c613d90d", "4e099409"),
                  (0x01471014, "3866070d", "c05bc208"),
                  (0x018960f2, "5915c50c", "e10a8008"),
                  (0x018997a6, "a5dec40c", "2dd47f08"),
                  (0x02096653, "f90f450c", "81050008"),
                  (0x02d93532, "1941750b", "a1363007"),
                  (0x02efc167, "e4b45e0b", "6caa1907"),
                  (0x03909c44, "07dabd0a", "8fcf7806"),
                  (0x03c5824a, "01f4880a", "89e94306"),
                  (0x03c5829e, "adf3880a", "35e94306"),
                  (0x03c583dc, "6ff2880a", "f7e74306"),
                  (0x03ce6abd, "8f0b800a", "17013b06"),
                  (0x0420fb6b, "e07a2d0a", "6870e805"),
                  (0x04371ee0, "6c57170a", "f44cd205"),
                  (0x045c5882, "ca1df209", "5213ad05"),
                  (0x048a46e3, "692fc409", "f1247f05"),
                  (0x0499bcad, "9fb9b409", "27af6f05"),
                  (0x0499d560, "eca0b409", "74966f05"),
                  (0x066e5ef5, "5617e007", "de0c9b03"),
                  (0x066e5f8d, "be16e007", "460c9b03"),
                  (0x066e676a, "e10ee007", "69049b03"),
                  (0x066e6c98, "b309e007", "3bff9a03"),
                  (0x067ef6b0, "9b7fcf07", "23758a03"),
                  (0x0682b77c, "cfbecb07", "57b48603"),
                  (0x068b09cc, "7f6cc307", "07627e03"),
                  (0x068b1040, "0b66c307", "935b7e03"),
                  (0x07356c17, "340a1907", "bcffd302"),
                  (0x08828de8, "63e8cb05", "ebdd8601"),
                  (0x08828e05, "46e8cb05", "cedd8601"),
                  (0x08828ec5, "86e7cb05", "0edd8601"),
                  (0x08828ee2, "69e7cb05", "f1dc8601"),
                  (0x0882a875, "d6cdcb05", "5ec38601"),
                  (0x0882a892, "b9cdcb05", "41c38601"),
                  (0x0882a956, "f5cccb05", "7dc28601"),
                  (0x0882a973, "d8cccb05", "60c28601"),
                  (0x0891ca7b, "d0abbc05", "58a17701"),
                  (0x08f6eab8, "948b5705", "1c811201")]
# THE L3+R3 EFFECT'S IMAGE LIFETIMES (2026-12-04, bsk; found with Swordpdf's handoff on the effect, confirmed live on the
# Pro 11.60). The effect's images are transient: each create in 0x386a0e0 gets "mov edi, first | last << 16" (passes),
# and the allocator (0x8530c20) lends a resource's 64 KiB pages to later resources after its last pass. When the render
# is smaller than the output, the descriptor fix (m3b3/upscale_live.inc, ul_fx_check) makes the effect's tonemap, blur
# and composite (about passes 0xa5-0xa7) read the render-size colour (last pass 0x92) and mask (0xaa) - after their
# pages may belong to another image: red / green 8x8 blocks at 1152..1280 and 1536 wide, clean at other sizes only by
# the packing. Both get the output-size pair's last pass, 0xac: with this, 1152x648 .. 1280x720 are clean. Costs pool
# space while they live - only for a render below the output (the payload applies it in the Pro's TAA mode).
fx_lifetime = [(0x03c6a184, "bf83009200", "bf8300ac00"),
               (0x03c6a1e0, "bf8300aa00", "bf8300ac00")]
# FIELD OF VIEW: ZiZc3's VI-Patch "view cave" v2 (src/asm/fov.asm + fov_fp.asm, GPL-3.0; the 16:9 filter and the widen
# rule from Kemerd's Broadside-RT, GPL-3.0), bytes as VI-Patch's payload publishes them (src/patches.h, group
# "FOV"), disassembled and checked against the asm before adding. Four hooks - the camera's viewport FOV, its
# previous-frame FOV (TAA / motion vectors stay consistent), the render slot's camera FOV and grcViewport::Perspective -
# call one routine: for a 16:9 (+-2 %) perspective under 160 degrees, tan(fov / 2) *= pct / 100 - an even zoom out,
# nothing stretched. pct is read from the bss word VI-Patch's payload writes live (0xe7c7f80, zero without it), else
# the third-person preset word in the read-only segment's padding (0x0a2c9f08; first person +8 is left 0, so first
# person stays as shipped), else 100. Every preset writes the same cave and hooks and its own preset word.
fov_cave = [(0x0936a270, "00" * 302, "e86e000000e9e900b1f7e864000000c4e3792285d4f1ffff01e9c601b1f75051524969d4b00000004801da8b0d771885058b82101d0000e8510000008982101d00005a5958f60558c78b0404e96be3b0f75051c5f97ec9c5f97ec0e82d000000c5f96ec05958c5fa118bdc060000e9611da0f850518b0d2d1885058b85d0f1ffffe807000000c5f96ec05958c381e92301df3f81f92c1a09000f878e0000003d000020430f838300000050488d055edc8505e8811c000075044883c0088b0885c975098b88881f70fb67e30383e9645885c97509833db5fbf5000074504883ec08894c2404890424d90424c7042435fa0e3cd80c24d9f2ddd8d9c0d80d8ffbf500dec1d9c0da4c2404c704240ad7233cd80c24dec1d9e8d9f3c70424e12ee542d80c24d91c248b04244883c408c3"),
            (0x0936bfa8, "00" * 80, "50518b0db0b38b0467e32dffc981e1d42b57004869c110010000488b0d9fb38b04e3154801c86a10598178105eea952b740b4883c010e2f14885e4eb10488b40184885c074f283b898000000025958c3"),
           (0x00e7a35b, "c5fa1085d0f1ffff", "e910ff4e080f1f00"),
           (0x00e7a44c, "c5fb1085d0f1ffff", "e929fe4e080f1f00"),
           (0x00e78625, "f605e8e3da0c04", "e9641c4f086690"),
           (0x01d6c03c, "c5fa118bdc060000", "e980e25f070f1f00")]
def fov(pct):
    return fov_cave + [(0x0a2c9f08, "00000000", pct.to_bytes(4, "little").hex())]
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
# The cycle itself (HSgod's 181-cycle fix, dcf9e1f; RVAs 0x14e7421 / 0x14e749f): the stock pick is "step % count" in the
# region's list, and that list holds only the sunny cycles. Patched, the pick is "(step * 67) % 181" straight into the
# master table of all 181 cycles (181 is prime: stepping by 67 visits every one), and the previous cycle the game blends
# from is "pick + 114" = "pick - 67" - wrapped by the game's own div by r9d (now 181) right after it, so always in range.
# The store of the list position into the caller's struct (+8) is dropped: it keeps the region index stored there a few
# instructions before, a small valid index rather than a pick that would overrun a 4..20-entry list. Original bytes
# read from the running game (base PS5, 01.002.001) and disassembled before adding.
weather_fix = [(0x057bb0f0, "554157", "31c0c3"),
               (0x018e7421, "488b74d608488d3cbf31d2440fb74cfe1041f7f1418957084c8b44fe08488b3d63fc2a0c418b0490488d34808d42ff",
                            "6bc043660f1f44000031d241b9b500000041f7f10f1f40000f1f440000488b3d63fc2a0c89d06690488d34808d4272"),
               (0x018e749f, "418b0c90", "89d16690")]
# STORY MODE WEATHER FIX: VI-Patch's "Weather fix" 3.3 (ZiZc3, TaPiOn- - the chapter findings - and idarius; GPL-3.0,
# github.com/ZiZc3/VI-Patch src/patches.h), bytes as VI-Patch publishes them, disassembled before adding. On 01.002.001
# the season stays winter all game. Hooked where the game updates it (0x0191bf25: the 7-byte "cmp dword [0xb3d2400], 0"
# there is run by the fix's own code, which then jumps back to 0x0191bf2c): only while the game's own schedule is in
# charge (the byte at 0xdb96d50 is 0, 0xdb96d68 is -1 and 0xdb96d4c - the weather type a script set last - is -1), it
# looks the story chapter up in the game's flag table (0xc7546b8 / 0xc7546c0) - chapter 1 winter, 2-3 spring, 4
# summer, 5 autumn - and calls the game's own season setter (0x57bacd0) under the game's lock (0xeab6f10, 0x401050 /
# 0x401000). Its state: 8 bytes of
# the image's free bss at 0xebc7f00 (our shared structs end at 0xebc7258, the world-wait counter is at 0xebc7ff8).
# Its 506 bytes of code sit in the text padding at 0x0936a400, where cave.inc moves our own code away from (cave_layout.h
# knows it as the VI-Patch Weather fix). The menu keeps it and Dynamic weather apart: they pull the weather two ways.
weather_story = [(0x0936a400, "00" * 506, "803d49c9820400752e833d58c98204ff7525833d33c98204007d1c8b0d97a23e0385c974124c8b0594a23e034d85c07406448d51ffeb0c833dc27f060200e9e91a5bf8bf295b1798be09f4516cba0c4ef3b0e87f0100007564bf5c3ab047be55d9f691baeaee02e4e869010000754ebf7e16c135bec9db4f6aba8a6d9d6fe8530100007538bfebf2f763bec9db4f6abac6fb1c01e83d0100007522bfbb2d6101be2a28ac3ebae3174cd7e827010000750cc60548da850500e97affffff3a153dda8505750e66833d35da8505000f8464ffffff534154415589f34189d44c8d2d1cda8505e8ab0000007246453a6500754a6641ff4d024439e27436413b5504753089d03de3174cd7741c3dc6fb1c0174153d8a6d9d6f740e3deaee02e474073d0c4ef3b0750b6641c16d0202e840000000415d415c5be9fcfeffff418955044439e27411e828000000e84600000072104439e2750b410fb6c40d00005802eb0b418045012073ca410fb6c441894500ebc0488d3d98c97405e8d36a09f789df4489e6e8490745fc488d3d82c97405e86d6a09f7c38b052ecb82040fb70d1fcb820439c8732f488b0d0ccb82044885c97423488d0440488d0cc18b050dcb82040fb7511039d0730d488b4908488d04808b14c1f8c3f9c34189fb4521d3438d045b418b048085c0740c39f8740b41ffc34521d3ebe831c0c385c0c3"),
                 (0x0191bf25, "833dd464ab0900", "e9d6e4a407cccc")]
# lighter shadows and volumetrics: GPU time back for frame generation on a base PS5. The three reads of the graphics
# settings that pick the shadow map's tier (an index 0..3 into a table of sizes) and the volumetrics' raymarch and light
# tiers, each copied to a global the renderer uses: "mov eax, [rbx+...]" becomes "mov eax, 1" (shadow map tier 1) and
# "xor eax, eax" (volumetrics tier 0). Sites and values from LPZ Framegen (Lilpez, GPL-3.0; its GFX_FIX, on by default
# there for frame generation's headroom), by way of Roospi22's #170; no code from it is included.
light_gfx = [(0x04374417, "8b83640c0000", "b80100000090"),   # shadow map tier -> 1
             (0x043741b9, "8b83a80d0000", "31c090909090"),   # volumetrics raymarch tier -> 0
             (0x043741c5, "8b83a40d0000", "31c090909090")]   # volumetrics light tier -> 0
variants = [
  ("60 FPS", "Criminal's original. Requires 120 HZ screen and 120 HZ forced on in settings menu of PS Patch System.", "Criminal", fps),
  ("Full refresh (60 Hz: 60 cap, 120 Hz: uncapped)", "Untested. Flip rate 0 instead of 1: caps at the screen refresh. 60 Hz screen = 60 without forcing 120 Hz; 120 HZ forced = no cap below 120, use with VRR (Apply to Unsupported Games). Enable only one the game patch.", "Criminal + flip-rate edit", fps + flip(0)),
  ("PSSR off (frame generation on backports that keep PSSR)", "Makes the game use its non-PSSR upscaler, as the 13.00 backport does: the frame generation reads its motion vectors there. Needed on 11.60 backports that leave the PSSR check alone. Can be combined with one FPS patch.", "ps5-mvfg", pssr_off),
  ("GPU memory -1 GiB (base PS5 frame generation)", "Base PS5: makes the game's single 6236 MiB GPU memory block 1 GiB smaller, so the frame generation's display buffers and memory fit (a base PS5 has ~76 MiB spare, and the game stops at startup without this). Tested on a base PS5, 11.40: plays normally, frame generation runs at stock resolution. Not needed on a PS5 Pro.", "ps5-mvfg", arena_minus_1g),
  ("Built-in FPS counter", "The game's own FPS / CPU / GPU counter at the bottom of the screen, with its FPS and CPU fields fixed. Uses 36 bytes at 0x09369480 in the code's free tail: check other patches you combine it with do not use that range.", "ps5-mvfg", fps_counter),
  ("Motion blur off (cleaner generated frames)", "Turns the game's motion blur off at both places it is read: the blur smears what frame generation interpolates (fewer smeared edges around the player and cars). Sites from leomars32012-cyber's FPS unlocker, as used by LPZ Framegen (Lilpez). Can be combined with the other patches.", "leomars32012-cyber / LPZ Framegen", motion_blur_off),
  ("Locked 40 FPS (120 Hz)", "Untested. Flip rate 2 with 120 HZ forced: every 3rd vblank = even 40 fps. Enable only one the game patch.", "Criminal + flip-rate edit", fps + flip(2)),
  ("PSSR scale 35 % (1344x756 at 4K)", "PS5 Pro with PSSR: PSSR renders 1344x756 and upscales to 4K. Needs a frame generation build made for that size.", "NBT, Criminal, HSgod, ZiZc3, EizoVoid, leomars32012-cyber", pssr_35),
  ("PSSR scale 50 % (1920x1080 at 4K)", "PS5 Pro with PSSR: PSSR renders 1920x1080 and upscales to 4K - sharper than 35 %, lighter than the game's own size. Enable only one PSSR scale entry (the same place).", "NBT, Criminal, HSgod, ZiZc3, EizoVoid, leomars32012-cyber (the 35 % entry at 0.5)", pssr_50),
  ("PSSR jitter 128 phases (for PSSR 35 %)", "PS5 Pro with PSSR at 35 %: the upscaler's sub-pixel jitter repeats after 128 frames instead of 32, as the larger upscale needs. Fewer flickering dots where bright sky shows through foliage.", "bsk193", pssr_jitter),
  ("PSSR texture bias for 35 %", "PS5 Pro with PSSR at 35 %: the texture LOD bias loses its extra -1 (-1.51 instead of -2.51), about what the game uses at its own PSSR size. Less sparkle on foliage; distant textures slightly softer.", "bsk193", pssr_lodbias),
  ("PS5 preset on PS5 Pro with PSSR", "The game uses the base PS5's graphics configuration on a Pro, PSSR kept: more frames a second.", "Criminal, Raul (VI-Patch)", ps5_preset),
  ("PS5 preset on PS5 Pro with TAA", "PS5 Pro with PSSR off: the game uses the base PS5's graphics configuration and its own TAA upscaler. No flashing dots where bright sky shows through foliage; softer than PSSR.", "Criminal, Raul (VI-Patch)", ps5_preset_taa),
  ("L3+R3 effect image lifetimes (render below output)", "Keeps the L3+R3 / aim / throw effect's render-size images alive until the effect's last read, so no other image reuses their memory first (red / green blocks at some render sizes). For a render below the output only.", "bsk", fx_lifetime),
  ("Skip intro logos", "Skips the logo movie at startup.", "ZiZc3", skip_intro),
  ("Close game fix", "Fixes the hang and the CE-108255-1 error when you close the game from the PS menu after loading a save.", "Eizovoid", close_fix),
  ("Dynamic weather", "Experimental. Skips the calendar forecast and lets the weather cycle pick from all 181 of the game's cycles (rain, clouds, storms), not only the region's sunny list.", "HSgod", weather_fix),
  ("Story Mode Weather Fix", "Fixes the weather staying in winter all game: the season follows the story chapter as designed (chapter 1 winter, chapters 2-3 spring, chapter 4 summer, chapter 5 autumn), set with the game's own season setter. Seasons set by missions are left alone. VI-Patch's Weather fix 3.3, chapter findings by TaPiOn-. Not together with Dynamic weather.", "ZiZc3, TaPiOn-, idarius (VI-Patch)", weather_story),
  ("Field of view 110 %", "Third person: the view 10 % wider (tan of half the angle x 1.1), proportions kept, cutscenes included; first person and other aspect ratios stay as shipped. Enable only one Field of view entry. ZiZc3's VI-Patch view cave, widen rule from Kemerd's Broadside-RT (GPL-3.0).", "ZiZc3, Kemerd", fov(110)),
  ("Field of view 120 %", "Third person: the view 20 % wider (tan of half the angle x 1.2), proportions kept, cutscenes included; first person and other aspect ratios stay as shipped. Enable only one Field of view entry. ZiZc3's VI-Patch view cave, widen rule from Kemerd's Broadside-RT (GPL-3.0).", "ZiZc3, Kemerd", fov(120)),
  ("Field of view 130 %", "Third person: the view 30 % wider (tan of half the angle x 1.3), proportions kept, cutscenes included; first person and other aspect ratios stay as shipped. Enable only one Field of view entry. ZiZc3's VI-Patch view cave, widen rule from Kemerd's Broadside-RT (GPL-3.0).", "ZiZc3, Kemerd", fov(130)),
  ("Field of view 140 %", "Third person: the view 40 % wider (tan of half the angle x 1.4), proportions kept, cutscenes included; first person and other aspect ratios stay as shipped. Enable only one Field of view entry. ZiZc3's VI-Patch view cave, widen rule from Kemerd's Broadside-RT (GPL-3.0).", "ZiZc3, Kemerd", fov(140)),
  ("Lighter shadows and volumetrics (base PS5 headroom)", "Shadow map at tier 1 (1280, as LPZ Framegen names it) and the volumetrics (raymarch and light) at tier 0: GPU time back for frame generation on a base PS5. The frame generation payload puts it on by itself on a base PS5 (its menu: Game patches, Lighter shadows). Sites and values from LPZ Framegen (Lilpez). Can be combined with the other patches.", "LPZ Framegen (Lilpez)", light_gfx),
]
# the lighter-graphics patch shares no byte with any other built-in patch (it is on by default on a base PS5, so it is
# combined with every one of them)
def _overlap(a, al, b, bl): return a < b + bl and b < a + al
for name, note, author, lines in variants:
    if lines is light_gfx: continue
    for addr, o, n in lines:
        for la, lo, ln in light_gfx:
            if _overlap(addr, len(o) // 2, la, len(lo) // 2):
                sys.exit(f"light_gfx {la:#x} overlaps {name} {addr:#x}")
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
# (/data/ps5-fg/switches/patch-<id>, the in-game menu's "Game patches" page) at launch - no PS Patch System needed
if len(sys.argv) > 3:
    ids = {"60 FPS": "fps-unlock", "Full refresh": "fps-full", "PSSR off": "pssr-off", "GPU memory": "gpumem",
           "Built-in FPS": "fpscounter", "Motion blur off": "noblur", "Locked 40": "fps-40",
           "Skip intro": "skipintro", "Close game fix": "closefix", "PSSR scale 35": "pssr-35", "PSSR scale 50": "pssr-50",
           "PSSR jitter 128": "pssr-jitter", "PSSR texture bias": "pssr-lodbias",
           "PS5 preset on PS5 Pro with TAA": "ps5-preset-taa", "L3+R3 effect image": "fx-lifetime",
           "PS5 preset": "ps5-preset", "Dynamic weather": "weather", "Story Mode Weather Fix": "weather-story",
           "Field of view 110": "fov-110", "Field of view 120": "fov-120", "Field of view 130": "fov-130",
           "Field of view 140": "fov-140", "Lighter shadows": "lightgfx"}
    def pid_of(name):
        return next(v for k, v in ids.items() if name.startswith(k))
    def carr(h):
        return ", ".join(f"0x{h[i:i + 2]}" for i in range(0, len(h), 2))
    h = ["/* generated by patches/make_xml.py - do not edit. The game patches of patches/PPSA38500.xml (app 01.002.001),",
         " * each site with the original bytes it must hold before it is written: the one payload applies the ones",
         " * switched on (/data/ps5-fg/switches/patch-<id>) at launch, with the game stopped (native/one/patches.inc). */",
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
    h += ["};", f"#define GP_COUNT {len(variants)}",
          f"#define GP_LINE_MAX {max(len(o) // 2 for _, _, _, lines in variants for _, o, _ in lines)} /* the longest line, bytes */",
          f"#define GP_NLINES_MAX {max(len(lines) for _, _, _, lines in variants)} /* the most lines of one patch */"]
    open(sys.argv[3], 'w', encoding='utf-8', newline='\n').write('\n'.join(h) + '\n')
    print("wrote", sys.argv[3])
