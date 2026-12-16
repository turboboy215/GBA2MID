"""GBA2MID ROM scanner: finds the sound engine(s) of GBA ROMs and prints
Gamelist.xml entries (format: gba2mid-xml-format-spec.md v1).

Usage: python gbascan.py [-xml] <rom or folder> ...

Detection covers what can be found by signature: MP2K (stock m4a and the
Bit Generations re-implementation), GAX, Krawall, GBAMODPlay, MusyX, RARE,
FUH and ProTracker MOD modules, plus multiboot images inside the cart.
Anything else is reported as UNKNOWN and needs to be researched by hand.
"""
import os
import re
import struct
import sys
import zlib

LOGO_START = bytes.fromhex("24FFAE51699AA2213D84820A")  # first bytes of the Nintendo logo


def u16(d, o):
    return struct.unpack_from("<H", d, o)[0]


def u32(d, o):
    return struct.unpack_from("<I", d, o)[0]


# ---------------------------------------------------------------------------
# MP2K
# ---------------------------------------------------------------------------

# m4aSongNumStart: push {lr}; lsl r0,#16; ldr r2,[pc]; ldr r1,[pc]; lsr r0,#13; add r0,r2 ...
SELECTSONG = re.compile(
    rb"\x00\xB5\x00\x04[\x00-\xFF]\x4A[\x00-\xFF]\x49\x40\x0B\x40\x18\x83\x88\x59\x00\xC9\x18\x89\x00\x89\x18\x0A\x68\x01\x68\x10\x1C\x00\xF0",
    re.S)

# MP2K clock (length) table: 49 bytes
CLOCK_TABLE = bytes([0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
                     16, 17, 18, 19, 20, 21, 22, 23, 24, 28, 30, 32, 36, 40, 42, 44,
                     48, 52, 54, 56, 60, 64, 66, 68, 72, 76, 78, 80, 84, 88, 90, 92, 96])

# Bit Generations driver dispatch: subs r0,#0xBD ; cmp r0,#0x12   and  subs r0,#0xB1 ; cmp r0,#0x0B
BITGEN_DISPATCH_1 = bytes.fromhex("BD381228")
BITGEN_DISPATCH_2 = bytes.fromhex("B1380B28")


class Space:
    """One part's address space: a cart (0x08000000 + file) or a multiboot image (0x02000000)."""

    def __init__(self, data, base, fileofs=0):
        self.data = data
        self.base = base
        self.fileofs = fileofs

    def ofs(self, ptr):
        o = ptr - self.base
        if 0 <= o < len(self.data):
            return o
        if self.base == 0x08000000 and 0x09000000 <= ptr < 0x0A000000:
            o = ptr - 0x09000000 + 0x01000000
            if 0 <= o < len(self.data):
                return o
        return None

    def valid(self, ptr, align=1):
        return ptr % align == 0 and self.ofs(ptr) is not None


def mp2k_header_ok(sp, hptr):
    o = sp.ofs(hptr)
    if o is None or hptr & 3 or o + 8 > len(sp.data):
        return False
    ntr = sp.data[o]
    if ntr > 16:
        return False
    vg = u32(sp.data, o + 4)
    if ntr == 0:
        return True  # dummy song (often song 0); the voicegroup word is not used
    if not sp.valid(vg, 4):
        return False
    if o + 8 + 4 * ntr > len(sp.data):
        return False
    for t in range(ntr):
        tp = u32(sp.data, o + 8 + 4 * t)
        to = sp.ofs(tp)
        if to is None:
            return False
        b = sp.data[to]
        if b < 0x80:  # a track starts with a command
            return False
    return True


def mp2k_count(sp, tofs, stride=8):
    """Count song table entries starting at file offset tofs of the space."""
    n = 0
    d = sp.data
    while tofs + n * stride + stride <= len(d):
        e = tofs + n * stride
        p = u32(d, e)
        if not mp2k_header_ok(sp, p):
            break
        if stride == 8:
            ms, me = u16(d, e + 4), u16(d, e + 6)
            if ms > 31 or me > 31:
                break
        n += 1
    return n


def find_m4a(sp):
    """Stock m4a: SelectSong signature -> song table. Returns list of (table ptr, entries, sigofs)."""
    out = []
    for m in SELECTSONG.finditer(sp.data):
        o = m.start()
        if o & 1:
            continue
        # ldr r1,[pc,#imm] at o+6 loads gSongTable (add r0,r1 follows); r2 is gMPlayTable
        imm = sp.data[o + 6] * 4
        lit = ((o + 6 + 4) & ~3) + imm
        if lit + 4 > len(sp.data):
            continue
        tptr = u32(sp.data, lit)
        tofs = sp.ofs(tptr)
        if tofs is None:
            continue
        out.append((tptr, mp2k_count(sp, tofs), o))
    return out


def scan_song_tables(sp, minimum=4):
    """Brute-force scan for MP2K song tables (8-byte entries). Returns [(ptr, entries)]."""
    d = sp.data
    res = []
    o = 0
    end = len(d) - 8
    # quick prefilter: entry word must look like a pointer into the space
    hi = (sp.base >> 24) & 0xFF
    while o < end:
        if d[o + 3] == hi or (hi == 8 and d[o + 3] == 9):
            n = mp2k_count(sp, o)
            if n >= minimum:
                res.append((sp.base + o, n))
                o += n * 8
                continue
        o += 4
    return res


def has_smsh(d):
    # m4a SoundInfo ident "Smsh" (0x68736D53) as a literal, or its +1 lock value
    return d.find(b"Smsh") >= 0 or d.find(struct.pack("<I", 0x68736D54)) >= 0


def find_bitgen(sp):
    d = sp.data
    a = d.find(BITGEN_DISPATCH_1)
    b = d.find(BITGEN_DISPATCH_2)
    c = d.find(CLOCK_TABLE)
    return a, b, c


# ---------------------------------------------------------------------------
# Other engines (signatures only)
# ---------------------------------------------------------------------------

def find_string(d, pat):
    m = re.search(pat, d)
    if not m:
        return None
    return m.start(), m.group().decode("latin-1")


MUSYX_REGS = bytes.fromhex("640000046C000004740000047C00000462000004680000047200000478000004")
FUH_STEP = bytes.fromhex("5E7A1D008F731D00C26C1D00")
FUH_VIB = bytes.fromhex("000C1825303C47515A626A7076 7A7D7F807F7D7A".replace(" ", ""))
# QuickThunder (AudioArts): Thumb code found in every QuickThunder game on the compatibility sheet (54 ROMs; given by Will)
QUICKTHUNDER_CODE = bytes.fromhex("8000374909183 74A4C780134D37F9C42".replace(" ", ""))
ALPHADREAM_OPS = re.compile(rb"\xE0\x38\x0A\x1C\x1F\x28..\x80\x00.\x49\x40\x18", re.S)


def find_mods(sp):
    """ProTracker-style modules: tag at +0x438."""
    d = sp.data
    out = []
    for tag in (b"M.K.", b"M!K!", b"FLT4", b"4CHN", b"6CHN", b"8CHN"):
        for m in re.finditer(re.escape(tag), d):
            h = m.start() - 0x438
            if h < 0 or h & 3:
                continue
            songlen = d[h + 0x3B6]
            if not (1 <= songlen <= 128):
                continue
            orders = d[h + 0x3B8:h + 0x3B8 + 128]
            if max(orders) >= 128:
                continue
            # Sample headers must be sane (Taxi 3 has "M.K." in unrelated data): finetune 0-15,
            # volume 0-64, the loop inside the sample, and at least one sample
            ok = True
            used = 0
            for i in range(31):
                sh = h + 20 + i * 30
                ln = (d[sh + 22] << 8 | d[sh + 23]) * 2
                ls = (d[sh + 26] << 8 | d[sh + 27]) * 2
                ll = (d[sh + 28] << 8 | d[sh + 29]) * 2
                if d[sh + 24] > 15 or d[sh + 25] > 64:
                    ok = False
                    break
                if ln:
                    used += 1
                    if ll > 2 and ls + ll > ln and ls // 2 + ll > ln:
                        ok = False
                        break
            if not ok or used == 0:
                continue
            out.append(sp.base + h)
    return sorted(set(out))


def other_engines(sp):
    d = sp.data
    found = []
    s = find_string(d, rb"GAX Sound Engine[ -~]*")
    if s:
        found.append(("GAX", s[0], s[1].strip()))
    for pat in (rb"\$Id: player\.c,v[ -~]*", rb"\$Id: Krawall[ -~]*", rb"Synk, Kienzl[ -~]*"):
        s = find_string(d, pat)
        if s:
            found.append(("KRAWALL", s[0], s[1].strip()))
            break
    s = find_string(d, rb"GBAMOD(1\.|2\.|30)")
    if s:
        ver = {"GBAMOD1.": "v1", "GBAMOD2.": "v2", "GBAMOD30": "v3"}.get(s[1], s[1])
        found.append(("GBAMODPLAY", s[0], "GBAMODPlay %s data at file 0x%X" % (ver, s[0])))
    o = d.find(MUSYX_REGS)
    if o >= 0 and d[o + 0x40:o + 0x80] == b"\x7F" * 64:
        found.append(("MUSYX", o, "MusyX register-pointer table at 0x%08X" % (sp.base + o)))
    s = find_string(d, rb"AUDIO ERROR, midi_command table exceeded")
    if s:
        found.append(("RARE", s[0], "RARE driver (\"AUDIO ERROR, midi_command table exceeded\" at 0x%08X)" % (sp.base + s[0])))
    o = d.find(FUH_STEP)
    if o >= 0:
        found.append(("FUH", o, "FUH step table at 0x%08X" % (sp.base + o)))
    o = d.find(QUICKTHUNDER_CODE)
    if o >= 0:
        found.append(("QUICKTHUNDER", o, "QuickThunder code at 0x%08X" % (sp.base + o)))
    m = ALPHADREAM_OPS.search(d)
    if m and m.start() % 2 == 0:
        found.append(("ALPHADREAM", m.start(), "AlphaDream opcode-table code at 0x%08X" % (sp.base + m.start())))
    # Polarium/Digidrive event-list driver: 11 Thumb handler pointers, then sample headers at 15768 Hz
    for m in re.finditer(re.escape(bytes.fromhex("01000000983D0000")), d):
        h = m.start() - 44
        if h >= 0 and h % 4 == 0 and all((u32(d, h + 4 * i) & 1) and sp.valid(u32(d, h + 4 * i) & ~1)
                                         for i in range(11)):
            found.append(("POLARIUM", h, "Polarium/Digidrive event-list driver: handler table at 0x%08X" % (sp.base + h)))
            break
    s = find_string(d, rb"Digital Illusions Canada")
    if s:
        found.append(("DICE?", s[0], "credits name Digital Illusions Canada: probably DICE's in-house driver (not identified yet)"))
    s = find_string(d, rb"MagicPockets\.com")
    if s:
        # Magic Pockets is the developer studio (its name is also used as ROM padding); its games use
        # AudioArts' QuickThunder or Shin'en's GAX for sound, so this says nothing about the engine.
        found.append(("DEVELOPER?", s[0], "developed by Magic Pockets (\"www.MagicPockets.com\" string): its games use QuickThunder (AudioArts) or GAX (Shin'en) for sound"))
    s = find_string(d, rb"Not enough RAM for sound mixer")
    if s:
        found.append(("RADRIVER", s[0], "\"Not enough RAM for sound mixer\" string at 0x%08X" % (sp.base + s[0])))
    return found


# ---------------------------------------------------------------------------
# Multiboot images
# ---------------------------------------------------------------------------

def header_checksum_ok(d, o):
    c = 0
    for i in range(0xA0, 0xBD):
        c = (c - d[o + i]) & 0xFF
    c = (c - 0x19) & 0xFF
    return c == d[o + 0xBD]


def find_multiboot(d):
    out = []
    for m in re.finditer(re.escape(LOGO_START), d):
        o = m.start() - 4
        if o <= 0 or o & 3:
            continue
        if d[o + 3] != 0xEA:  # b <entry>
            continue
        if not header_checksum_ok(d, o):
            continue
        title = d[o + 0xA0:o + 0xAC].split(b"\0")[0].decode("latin-1").strip()
        code = d[o + 0xAC:o + 0xB0].decode("latin-1")
        out.append((o, title, code))
    return out


# ---------------------------------------------------------------------------

def analyse_space(sp, is_cart):
    """Return a list of program dicts for one address space."""
    progs = []
    notes = []
    d = sp.data

    tables = find_m4a(sp)
    bg = find_bitgen(sp)
    if tables:
        seen = set()
        for tptr, n, sig in tables:
            if (tptr, n) in seen:
                continue
            seen.add((tptr, n))
            if n == 0:
                notes.append("m4a SelectSong at 0x%08X but its song table 0x%08X is empty" % (sp.base + sig, tptr))
                continue
            progs.append({"engine": "MP2K", "variant": "m4a", "table": tptr, "entries": n})
    elif bg[0] >= 0 and bg[1] >= 0 and not has_smsh(d):
        cands = scan_song_tables(sp, 8)
        if cands:
            tptr, n = max(cands, key=lambda c: c[1])
            notes.append("Bit Generations MP2K driver (dispatch at 0x%08X / 0x%08X, clock table 0x%08X)" %
                         (sp.base + bg[0], sp.base + bg[1], sp.base + bg[2] if bg[2] >= 0 else 0))
            progs.append({"engine": "MP2K", "variant": "bitgen", "table": tptr, "entries": n})

    for eng, ofs, text in other_engines(sp):
        if eng.endswith("?"):
            notes.append(text)  # a hint, not an engine signature
        else:
            progs.append({"engine": eng, "incomplete": True, "note": text})

    mods = find_mods(sp) if not any(p["engine"] == "GBAMODPLAY" for p in progs) else []
    if mods:
        progs.append({"engine": "MOD", "mods": mods})

    if not progs and has_smsh(d):
        # m4a built differently (no stock SelectSong): take the largest song table found by scanning
        cands = scan_song_tables(sp, 4)
        if cands:
            tptr, n = max(cands, key=lambda c: c[1])
            notes.append("m4a code without the stock SelectSong signature; song table found by scanning")
            progs.append({"engine": "MP2K", "variant": "m4a", "table": tptr, "entries": n, "scanned": True})
        else:
            notes.append("m4a \"Smsh\" ident present but no song table found")
            progs.append({"engine": "MP2K", "incomplete": True, "note": "m4a code present, song table not located"})
    return progs, notes


def scan_rom(path):
    d = open(path, "rb").read()
    info = {
        "path": path,
        "name": os.path.splitext(os.path.basename(path))[0],
        "code": d[0xAC:0xB0].decode("latin-1"),
        "rev": d[0xBC],
        "crc": zlib.crc32(d) & 0xFFFFFFFF,
        "size": len(d),
    }
    parts = []
    cart = Space(d, 0x08000000)
    progs, notes = analyse_space(cart, True)
    parts.append({"progs": progs, "notes": notes})

    mbs = find_multiboot(d)
    for i, (o, title, code) in enumerate(mbs):
        # an image ends at the next one (or after 256 KiB, all a client can hold)
        size = min(0x40000, len(d) - o)
        if i + 1 < len(mbs):
            size = min(size, mbs[i + 1][0] - o)
        mb = Space(d[o:o + size], 0x02000000, o)
        mprogs, mnotes = analyse_space(mb, False)
        # keep multiboot parts that have their own sound program
        mprogs = [p for p in mprogs if p["engine"] == "MP2K" and not p.get("incomplete") and not p.get("scanned")]
        if mprogs:
            parts.append({"multiboot": True, "fileofs": o, "title": title, "code": code,
                          "progs": mprogs, "notes": ["client header: %s" % (title or "(blank)")]})
    info["parts"] = parts
    return info


def xml_escape(s):
    return s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;").replace("--", "- -")


def program_xml(p, pid, ind):
    out = []
    if p.get("note"):
        out.append(ind + "<!-- %s -->" % xml_escape(p["note"]))
    eng = p["engine"].rstrip("?")
    if p["engine"].endswith("?"):
        eng = "UNKNOWN"
    if eng == "MP2K" and not p.get("incomplete"):
        out.append(ind + '<program id="%d" engine="MP2K" variant="%s" table="0x%08X" entries="%d"/>' %
                   (pid, p["variant"], p["table"], p["entries"]))
    elif eng == "MOD":
        out.append(ind + '<program id="%d" engine="MOD">' % pid)
        out.append(ind + "  <mods>")
        for a in p["mods"]:
            out.append(ind + '    <mod addr="0x%08X"/>' % a)
        out.append(ind + "  </mods>")
        out.append(ind + "</program>")
    else:
        out.append(ind + '<program id="%d" engine="%s" status="incomplete"/>' % (pid, eng))
    return out


def rom_xml(info):
    out = ["  <rom>",
           "    <name>%s</name>" % xml_escape(info["name"]),
           "    <gamecode>%s</gamecode>" % (xml_escape(info["code"]) if re.fullmatch(r"[ -~]{4}", info["code"]) else "????"),
           "    <rev>%d</rev>" % info["rev"],
           "    <crc32>%08X</crc32>" % info["crc"],
           "    <parts>"]
    pid = 1
    nmb = sum(1 for p in info["parts"] if p.get("multiboot"))
    for part in info["parts"]:
        if part.get("multiboot"):
            mbname = "Multiboot" if nmb == 1 else "Multiboot %d" % (pid - 1)
            out.append('      <part id="%d" name="%s" type="multiboot" fileOfs="0x%X">' % (pid, mbname, part["fileofs"]))
        else:
            out.append('      <part id="%d">' % pid)
        for n in part["notes"]:
            out.append("        <!-- %s -->" % xml_escape(n))
        progs = part["progs"]
        if not progs:
            out.append("        <!-- no known sound engine signature found -->")
            progs = [{"engine": "UNKNOWN", "incomplete": True}]
        for i, p in enumerate(progs):
            out += program_xml(p, i + 1, "        ")
        out.append("      </part>")
        pid += 1
    out += ["    </parts>", "  </rom>"]
    return "\n".join(out)


def main():
    args = sys.argv[1:]
    as_xml = False
    if args and args[0] == "-xml":
        as_xml = True
        args = args[1:]
    files = []
    for a in args:
        if os.path.isdir(a):
            files += [os.path.join(a, f) for f in os.listdir(a) if f.lower().endswith(".gba")]  # NTFS (Explorer) order
        else:
            files.append(a)
    for f in files:
        info = scan_rom(f)
        if as_xml:
            print(rom_xml(info))
        else:
            print("%s | %s rev %d | %08X" % (info["name"], info["code"], info["rev"], info["crc"]))
            for part in info["parts"]:
                for n in part["notes"]:
                    print("   note:", n)
                for p in part["progs"]:
                    print("   ", {k: (hex(v) if isinstance(v, int) and k == "table" else v) for k, v in p.items() if k != "mods"},
                          ("%d mods" % len(p["mods"])) if "mods" in p else "")
        sys.stdout.flush()


if __name__ == "__main__":
    main()
