"""Write native/one/fingerprint.h: an FNV-1a 64 hash over the eboot code the payloads depend on, from the decrypted
dump (it matches the running game byte for byte, HANDOFF item 34). The one payload recomputes it from the live game
(mdbg reads) before m2inj writes anything, and refuses on any other build. Read-only.

usage: python -I eboot_fingerprint.py [--elf eboot.elf] [--out ../one/fingerprint.h]
"""
import argparse, os, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # localcfg is next to this script (-I leaves it off sys.path)
import localcfg  # noqa: E402 - console address and local paths: env vars or native/tools/local.json (not in git)

ap = argparse.ArgumentParser()
ap.add_argument("--elf", default=None)
ap.add_argument("--out", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "one", "fingerprint.h"))
a = ap.parse_args()
a.elf = a.elf or localcfg.require("eboot")

# (va, length, why) - all in the file-backed executable segment, base-relative
REGIONS = [
    (0x8f678e0, 0x10, "RegisterBuffers2 PLT stub (m2inj's hook)"),
    (0x8f69210, 0x10, "SetFlip PLT stub (m3b3c's hook)"),
    (0x8f67558, 0x8, "the PSSR availability check's PLT stub, its last 8 bytes (the first 8 are checked apart)"),
    (0x2afbfc0, 0x100, "the fallback upscaler's constructor"),
    (0x62e8200, 0xe00, "the upscaler's shader-slot setup"),
    (0x62eae60, 0x800, "the upscaler's apply (mvview's hook, the world wait)"),
]
# the cave m2inj and m3b3c write into: past the text's file end, the zero-filled rest of its last page (m4b measured
# it all zero) - checked separately as "one repeated byte", like gta6fg.c's stub gap check
CAVE = (0x8f6a000, 0x2000)
# the PSSR availability check's PLT stub (libkernel yu17wG8L5FI): its first 8 bytes are the game's own
# (ff 25 <disp32> 68 06 = jmp [GOT]; push) on firmware that runs the game natively, or the 13.00 backport's
# 31 c0 c3 (xor eax,eax; ret) - which ps-patch-system's "PSSR off" patch and the payload also write. Emitted as the
# original head; checks.inc accepts either.
PSSR_VA = 0x8f67550
PSSR_ORIG_HEAD = bytes.fromhex("ff250a3348016806")
PSSR_PATCH = bytes.fromhex("31c0c3")

data = open(a.elf, "rb").read()
phoff, = struct.unpack_from("<Q", data, 0x20)
phnum, = struct.unpack_from("<H", data, 0x38)
phs = [struct.unpack_from("<IIQQQQQQ", data, phoff + i * 56) for i in range(phnum)]
text = next(p for p in phs if p[0] == 1 and p[1] & 1)
t_off, t_va, t_fsz, t_msz = text[2], text[3], text[5], text[6]
assert t_va + t_fsz <= CAVE[0] and CAVE[0] + CAVE[1] <= ((t_va + t_msz + 0x3fff) & ~0x3fff), "cave not in the text's last page"

def fnv(bs, h=0xcbf29ce484222325):
    for b in bs:
        h = ((h ^ b) * 0x100000001b3) & 0xffffffffffffffff
    return h

h = 0xcbf29ce484222325
region_bytes, region_fnv = [], []
for va, n, why in REGIONS:
    assert t_va <= va and va + n <= t_va + t_fsz, "%#x not in the file-backed text segment" % va
    bs = data[t_off + va - t_va: t_off + va - t_va + n]
    region_bytes.append(bs)
    region_fnv.append(fnv(bs))  # each region on its own, to say WHICH one differs
    h = fnv(bs, h)              # the combined hash, in order (the normal check)
    print("%#x +%#x  %s" % (va, n, why))
head = data[t_off + PSSR_VA - t_va: t_off + PSSR_VA - t_va + 8]
assert head == PSSR_ORIG_HEAD or head == PSSR_PATCH + PSSR_ORIG_HEAD[3:], "PSSR stub head %s is neither form" % head.hex()
# the TileHeap size's movabs immediates (its allocation at 0x85443a2 and every capacity check): the payload
# shrinks all of them together (reg_shared.h TILEHEAP_SHRINK) to make room for the frame generation's memory
TILEHEAP_ORIG = 0x185c00000
text_bytes = data[t_off: t_off + t_fsz]
needle = TILEHEAP_ORIG.to_bytes(8, "little")
tileheap_sites, i = [], text_bytes.find(needle)
while i >= 0:
    if text_bytes[i - 2] in (0x48, 0x49) and 0xb8 <= text_bytes[i - 1] <= 0xbf:  # movabs r64, imm64
        tileheap_sites.append(t_va + i)
    i = text_bytes.find(needle, i + 1)
assert 0x85443a4 in tileheap_sites, "the TileHeap allocation's immediate is not where m2inj reads it"
print("TileHeap size immediates: %s" % " ".join("%#x" % v for v in tileheap_sites))
# the game asks the PSSR stub once and caches the answer in a byte (every call site: call stub; test eax,eax;
# lea rdi,[guard]; setne [flag]). On 13.60 that happens before the payload's game check, so the payload also clears
# the cached byte; with it set the game picks upscaler mode 5 (PSSR) and never calls the fallback's apply
pssr_flags = set()
i = text_bytes.find(b"\xe8")
while i >= 0:
    if (t_va + i + 5 + int.from_bytes(text_bytes[i + 1: i + 5], "little", signed=True) == PSSR_VA
            and text_bytes[i + 5: i + 10] == b"\x85\xc0\x48\x8d\x3d" and text_bytes[i + 14: i + 17] == b"\x0f\x95\x05"):
        pssr_flags.add(t_va + i + 21 + int.from_bytes(text_bytes[i + 17: i + 21], "little", signed=True))
    i = text_bytes.find(b"\xe8", i + 1)
assert len(pssr_flags) == 1, "the PSSR answer's cached byte: %s" % sorted(hex(v) for v in pssr_flags)
PSSR_FLAG_VA = pssr_flags.pop()
print("PSSR answer cached at %#x" % PSSR_FLAG_VA)

expected = b"".join(region_bytes)  # the diagnostic build embeds these to show the differing bytes

NL = chr(10)
with open(a.out, "w", newline=NL) as f:
    f.write("/* generated by native/tools/eboot_fingerprint.py from the decrypted PPSA38500 eboot - do not edit */" + NL)
    f.write("#pragma once" + NL + "static const struct { uint32_t va, len; } FP_REGIONS[] = {" + NL)
    for va, n, why in REGIONS:
        f.write("    {%#x, %#x}, /* %s */" % (va, n, why) + NL)
    f.write("};" + NL + "#define FP_HASH 0x%016xull" % h + NL)
    f.write("#define FP_CAVE_VA %#xu" % CAVE[0] + NL + "#define FP_CAVE_LEN %#xu /* must read as one repeated byte */" % CAVE[1] + NL)
    f.write("#define FP_PSSR_VA %#xu" % PSSR_VA + NL)
    f.write("#define FP_PSSR_ORIG_HEAD 0x%016xull /* first 8 bytes, little-endian: jmp [GOT]; push */"
            % int.from_bytes(PSSR_ORIG_HEAD, "little") + NL)
    f.write("#define FP_PSSR_OFF_HEAD 0x%016xull /* the same with xor eax,eax; ret over its first 3 bytes */"
            % int.from_bytes(PSSR_PATCH + PSSR_ORIG_HEAD[3:], "little") + NL)
    f.write("#define FP_PSSR_FLAG_VA %#xu /* the game's cached answer of the stub (1 = PSSR), cleared to 0 */"
            % PSSR_FLAG_VA + NL)
    f.write("static const uint32_t FP_TILEHEAP_SITES[] = {%s}; /* movabs imm64 = 0x%x */"
            % (", ".join("%#x" % v for v in tileheap_sites), TILEHEAP_ORIG) + NL)
    # per-region hashes (one-way, safe to commit): used to say WHICH region differs
    f.write("static const unsigned long long FP_REGION_FNV[] = {" + ", ".join("0x%016xull" % x for x in region_fnv) + "};" + NL)

# the expected bytes go in a SEPARATE, git-ignored file (raw game code): only the diagnostic (ONE_DIAG) build uses it,
# to show the differing bytes. Kept out of the repo so no fragment of the game's code is published.
bytes_out = os.path.join(os.path.dirname(a.out), "fingerprint_bytes.h")
with open(bytes_out, "w", newline=NL) as f:
    f.write("/* generated by native/tools/eboot_fingerprint.py - raw game code bytes, git-ignored; used only by ONE_DIAG */" + NL)
    f.write("#pragma once" + NL + "static const unsigned char FP_BYTES[] = {" + NL)
    for i in range(0, len(expected), 20):
        f.write("    " + ",".join("0x%02x" % b for b in expected[i:i + 20]) + "," + NL)
    f.write("};" + NL)
print("fingerprint %016x -> %s (+ %s)" % (h, os.path.normpath(a.out), os.path.basename(bytes_out)))
