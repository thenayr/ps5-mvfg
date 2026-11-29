import sys
E, OUT = sys.argv[1], sys.argv[2]
data = open(E, 'rb').read()
BASE = 0x400000                      # patch address = ELF vaddr + 0x400000 (text file offset = vaddr + 0x4000)
def orig(addr, n):
    va = addr - BASE
    if va < 0x8f692dc: off = va + 0x4000                     # text
    elif 0xa3f0000 <= va < 0xa3f0000 + 0x7ee4b6: off = va - 0xa3f0000 + 0xa3f4000   # data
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
variants = [
  ("60 FPS", "Criminal's original. Requires 120 HZ screen and 120 HZ forced on in settings menu of PS Patch System.", "Criminal", fps),
  ("Full refresh (60 Hz: 60 cap, 120 Hz: uncapped)", "Untested. Flip rate 0 instead of 1: caps at the screen refresh. 60 Hz screen = 60 without forcing 120 Hz; 120 HZ forced = no cap below 120, use with VRR (Apply to Unsupported Games). Enable only one GTA VI patch.", "Criminal + flip-rate edit", fps + flip(0)),
  ("PSSR off (frame generation on backports that keep PSSR)", "Makes the game use its non-PSSR upscaler, as the 13.00 backport does: the frame generation reads its motion vectors there. Needed on 11.60 backports that leave the PSSR check alone. Can be combined with one FPS patch.", "ps5-mvfg", pssr_off),
  ("Locked 40 FPS (120 Hz)", "Untested. Flip rate 2 with 120 HZ forced: every 3rd vblank = even 40 fps. Enable only one GTA VI patch.", "Criminal + flip-rate edit", fps + flip(2)),
]
ok = True
for name, note, author, lines in variants:
    for addr, o, n in lines:
        got = orig(addr, len(o) // 2).hex()
        if got != o or len(o) != len(n): ok = False; print(f"MISMATCH {name} {addr:#x}: eboot {got} expected {o} new {n}")
print("all original bytes match this eboot" if ok else "NOT WRITING")
if not ok: sys.exit(1)
x = ['<?xml version="1.0" encoding="utf-8"?>', '<Patch>', '  <TitleID>', '    <ID>PPSA01547</ID>', '    <ID>PPSA29660</ID>', '    <ID>PPSA38500</ID>', '  </TitleID>']
for name, note, author, lines in variants:
    x.append(f'  <Metadata Title="Grand Theft Auto VI" Name="{name}" Note="{note}" Author="{author}" PatchVer="1.0" AppVer="01.002.001" AppElf="eboot.bin">')
    x.append('    <PatchList>')
    for addr, o, n in lines: x.append(f'      <Line Type="bytes" Address="{addr:#010x}" Value="{n}" />')
    x += ['    </PatchList>', '  </Metadata>']
x.append('</Patch>')
open(OUT, 'w', encoding='utf-8', newline='\n').write('\n'.join(x) + '\n')
print("wrote", OUT)
