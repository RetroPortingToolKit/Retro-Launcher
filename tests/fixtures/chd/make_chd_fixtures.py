#!/usr/bin/env python3
"""Write the CHD fixtures of tests/chd_reader_test.cpp. Generated data only.

    python3 tests/fixtures/chd/make_chd_fixtures.py [--out DIR] [--sources DIR]

From fixed seeds it builds three source sets as cue/bin:

  single_a   one MODE2/2352 track, 64 sectors
  single_b   one MODE2/2352 track, 64 sectors, different bytes
  two_track  the same kind of track 1, plus one AUDIO track of 30 sectors

and writes each as a CHD version 5 (codec cdzl, 8 frames per hunk, so track 1
spans 8 hunks), then nine refusal fixtures derived from single_a.chd:

  truncated.chd          the first half of single_a.chd
  wrong_magic.chd        tag "MComprHX"
  version4.chd           header version field 4
  no_cd_metadata.chd     the CD track metadata renamed to another tag
  track1_mode1.chd       track 1 declared MODE1_RAW
  parent.chd             a parent SHA-1 in the header
  stored_pregap.chd      track 1 PREGAP:150 PGTYPE:VMODE2_RAW (pregap in the file)
  virtual_pregap.chd     track 1 PREGAP:150 PGTYPE:MODE2_RAW (pregap not stored)
  bad_block_crc.chd      hunk 2 stored as an uncompressed deflate block with one
                         sector byte changed after its CRC was taken

expected.json holds, for each good CHD, the track count, the track 1 frames
and the CRC32, MD5, SHA-1 and SHA-256 of track 1 read back from the source
.bin (not from any CHD reader), and for each refusal the reader's error name.

The CHDs are written by this script, not by chdman: chdman is not available
on the machine these were made on. The writer follows MAME's CHD v5 layout
(header, compressed hunk map, metadata chain) as libchdr reads it.
--sources keeps the cue/bin sets; without it they go to a temporary folder.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import random
import struct
import sys
import tempfile
import zlib
from pathlib import Path

FRAME = 2448          # 2352 sector + 96 subcode
SECTOR = 2352
SUBCODE = 96
FRAMES_PER_HUNK = 8
HUNK = FRAME * FRAMES_PER_HUNK
PADDING = 4           # chdman pads each track to a multiple of 4 frames

CODEC_CDZL = b"cdzl"
TYPE_0 = 0            # first codec of the header (cdzl)
TYPE_NONE = 4         # hunk stored uncompressed
MDFLAGS_CHECKSUM = 0x01


def crc16(data: bytes) -> int:
    """CRC-16/CCITT-FALSE, as libchdr's crc16()."""
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) if crc & 0x8000 else (crc << 1)
            crc &= 0xFFFF
    return crc


def bcd(v: int) -> int:
    return ((v // 10) << 4) | (v % 10)


def mode2_sector(lba: int, rng: random.Random) -> bytes:
    """A raw MODE2 sector: sync, BCD MSF header, then a seeded 64-byte block
    repeated (compressible, distinct per seed and per sector)."""
    pos = lba + 150
    m, s, f = pos // 4500, (pos // 75) % 60, pos % 75
    head = b"\x00" + b"\xff" * 10 + b"\x00" + bytes([bcd(m), bcd(s), bcd(f), 2])
    block = bytes(rng.getrandbits(8) for _ in range(60)) + struct.pack(">I", lba)
    body = (block * (SECTOR // len(block) + 1))[: SECTOR - len(head)]
    return head + body


def audio_sector(rng: random.Random) -> bytes:
    block = bytes(rng.getrandbits(8) for _ in range(32))
    return (block * (SECTOR // len(block) + 1))[:SECTOR]


class Track:
    def __init__(self, number: int, kind: str, sectors: list[bytes]):
        self.number = number
        self.kind = kind                  # "MODE2_RAW" | "AUDIO"
        self.sectors = sectors

    def metadata(self, overrides: dict | None = None) -> bytes:
        o = {"type": self.kind, "pregap": 0, "pgtype": self.kind if self.kind == "AUDIO" else "MODE2_RAW"}
        o.update(overrides or {})
        text = (f"TRACK:{self.number} TYPE:{o['type']} SUBTYPE:NONE FRAMES:{len(self.sectors)} "
                f"PREGAP:{o['pregap']} PGTYPE:{o['pgtype']} PGSUB:NONE POSTGAP:0")
        return text.encode("ascii") + b"\x00"


def source_set(name: str, seed: int, with_audio: bool) -> list[Track]:
    rng = random.Random(seed)
    tracks = [Track(1, "MODE2_RAW", [mode2_sector(i, rng) for i in range(64)])]
    if with_audio:
        tracks.append(Track(2, "AUDIO", [audio_sector(rng) for _ in range(30)]))
    return tracks


def write_sources(name: str, tracks: list[Track], folder: Path) -> list[Path]:
    """Redump-style cue/bin. Returns the .bin paths, track 1 first."""
    bins = []
    cue = []
    for t in tracks:
        bin_name = f"{name} (Track {t.number:02d}).bin" if len(tracks) > 1 else f"{name}.bin"
        (folder / bin_name).write_bytes(b"".join(t.sectors))
        bins.append(folder / bin_name)
        mode = "MODE2/2352" if t.kind == "MODE2_RAW" else "AUDIO"
        cue += [f'FILE "{bin_name}" BINARY', f"  TRACK {t.number:02d} {mode}", "    INDEX 01 00:00:00"]
    (folder / f"{name}.cue").write_text("\r\n".join(cue) + "\r\n", encoding="ascii")
    return bins


def logical_frames(tracks: list[Track]) -> list[bytes]:
    """Every frame the CHD stores, in order, padding frames included."""
    frames = []
    for t in tracks:
        for s in t.sectors:
            if t.kind == "AUDIO":  # CHD keeps CD audio big-endian
                s = b"".join(s[i + 1:i + 2] + s[i:i + 1] for i in range(0, len(s), 2))
            frames.append(s + b"\x00" * SUBCODE)
        while len(frames) % PADDING:
            frames.append(b"\x00" * FRAME)
    return frames


def deflate_raw(data: bytes, level: int) -> bytes:
    c = zlib.compressobj(level, zlib.DEFLATED, -15)
    return c.compress(data) + c.flush()


def cdzl_block(hunk: bytes, base_level: int = 9) -> bytes:
    """MAME cdzl: ECC bitmap (none), 2-byte base length, deflate(sectors),
    deflate(subcode)."""
    base = b"".join(hunk[i * FRAME:i * FRAME + SECTOR] for i in range(FRAMES_PER_HUNK))
    sub = b"".join(hunk[i * FRAME + SECTOR:(i + 1) * FRAME] for i in range(FRAMES_PER_HUNK))
    base_c = deflate_raw(base, base_level)
    sub_c = deflate_raw(sub, 9)
    ecc = b"\x00" * ((FRAMES_PER_HUNK + 7) // 8)
    return ecc + struct.pack(">H", len(base_c)) + base_c + sub_c


class BitWriter:
    def __init__(self) -> None:
        self.bits: list[int] = []

    def write(self, value: int, count: int) -> None:
        for i in range(count - 1, -1, -1):
            self.bits.append((value >> i) & 1)

    def bytes(self) -> bytes:
        bits = self.bits + [0] * (-len(self.bits) % 8)
        return bytes(int("".join(map(str, bits[i:i + 8])), 2) for i in range(0, len(bits), 8))


def compressed_map(entries: list[tuple[int, int, int]], first_offset: int) -> bytes:
    """entries: (type, length, crc16) per hunk. A Huffman table with every one
    of the 16 map symbols at 4 bits (canonical code = the symbol), no RLE."""
    length_bits = max(1, max(length for _, length, _ in entries).bit_length())
    w = BitWriter()
    for _ in range(16):
        w.write(4, 4)                      # code length 4 for each symbol
    for typ, _, _ in entries:
        w.write(typ, 4)
    raw = bytearray()
    offset = first_offset
    for typ, length, crc in entries:
        if typ == TYPE_0:
            w.write(length, length_bits)
        w.write(crc, 16)
        stored = length if typ == TYPE_0 else HUNK
        raw += bytes([typ]) + stored.to_bytes(3, "big") + offset.to_bytes(6, "big") + crc.to_bytes(2, "big")
        offset += stored
    body = w.bytes()
    head = (struct.pack(">I", len(body)) + first_offset.to_bytes(6, "big") +
            struct.pack(">H", crc16(bytes(raw))) + bytes([length_bits, 0, 0, 0]))
    return head + body


def write_chd(path: Path, tracks: list[Track], *, meta_overrides: dict | None = None,
              meta_tag: bytes = b"CHT2", stored_hunk: int | None = None) -> None:
    frames = logical_frames(tracks)
    logical = b"".join(frames)
    hunk_count = (len(logical) + HUNK - 1) // HUNK
    padded = logical + b"\x00" * (hunk_count * HUNK - len(logical))

    header_size = 124
    blocks: list[bytes] = []
    entries: list[tuple[int, int, int]] = []
    for h in range(hunk_count):
        hunk = padded[h * HUNK:(h + 1) * HUNK]
        crc = crc16(hunk)
        if h == stored_hunk:
            # Sectors as a deflate "stored" block (level 0), so a changed byte
            # still inflates and only the block CRC can catch it. The block is
            # still smaller than the hunk, as libchdr requires.
            block = cdzl_block(hunk, base_level=0)
            assert len(block) < HUNK
            entries.append((TYPE_0, len(block), crc))
            blocks.append(block)
            continue
        block = cdzl_block(hunk)
        if len(block) < HUNK:
            entries.append((TYPE_0, len(block), crc))
            blocks.append(block)
        else:
            entries.append((TYPE_NONE, HUNK, crc))
            blocks.append(hunk)
    data = b"".join(blocks)
    map_offset = header_size + len(data)
    map_bytes = compressed_map(entries, header_size)
    meta_offset = map_offset + len(map_bytes)

    metas = [t.metadata((meta_overrides or {}).get(t.number)) for t in tracks]
    meta_blob = bytearray()
    pos = meta_offset
    for i, m in enumerate(metas):
        nxt = pos + 16 + len(m) if i + 1 < len(metas) else 0
        meta_blob += meta_tag + bytes([MDFLAGS_CHECKSUM]) + len(m).to_bytes(3, "big") + nxt.to_bytes(8, "big") + m
        pos += 16 + len(m)

    raw_sha1 = hashlib.sha1(logical).digest()
    meta_hashes = sorted(meta_tag + hashlib.sha1(m).digest() for m in metas)
    overall = hashlib.sha1(raw_sha1 + b"".join(meta_hashes)).digest()
    header = (b"MComprHD" + struct.pack(">II", header_size, 5) + CODEC_CDZL + b"\x00" * 12 +
              struct.pack(">QQQII", len(logical), map_offset, meta_offset, HUNK, FRAME) +
              raw_sha1 + overall + b"\x00" * 20)
    assert len(header) == header_size
    path.write_bytes(header + data + map_bytes + bytes(meta_blob))


def track1_digests(bin_path: Path) -> dict:
    data = bin_path.read_bytes()
    return {
        "bytes": len(data),
        "crc32": format(zlib.crc32(data) & 0xFFFFFFFF, "08x"),
        "md5": hashlib.md5(data).hexdigest(),
        "sha1": hashlib.sha1(data).hexdigest(),
        "sha256": hashlib.sha256(data).hexdigest(),
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--out", type=Path, default=Path(__file__).resolve().parent)
    ap.add_argument("--sources", type=Path, default=None)
    args = ap.parse_args()
    out: Path = args.out
    out.mkdir(parents=True, exist_ok=True)

    sets = {
        "single_a": source_set("single_a", 1001, False),
        "single_b": source_set("single_b", 2002, False),
        "two_track": source_set("two_track", 3003, True),
    }
    expected: dict = {"good": {}, "refused": {}}
    with tempfile.TemporaryDirectory() as tmp:
        src_root = args.sources or Path(tmp)
        for name, tracks in sets.items():
            folder = src_root / name
            folder.mkdir(parents=True, exist_ok=True)
            bins = write_sources(name, tracks, folder)
            write_chd(out / f"{name}.chd", tracks)
            entry = {"tracks": len(tracks), "track1_frames": len(tracks[0].sectors)}
            entry.update(track1_digests(bins[0]))
            expected["good"][f"{name}.chd"] = entry

    a = sets["single_a"]
    good = (out / "single_a.chd").read_bytes()

    def derived(name: str, data: bytes, error: str) -> None:
        (out / name).write_bytes(data)
        expected["refused"][name] = error

    derived("truncated.chd", good[: len(good) // 2], "truncated")
    derived("wrong_magic.chd", b"MComprHX" + good[8:], "not_chd")
    derived("version4.chd", good[:12] + struct.pack(">I", 4) + good[16:], "unsupported_version")
    derived("parent.chd", good[:104] + bytes(range(1, 21)) + good[124:], "has_parent")

    write_chd(out / "no_cd_metadata.chd", a, meta_tag=b"XXXX")
    expected["refused"]["no_cd_metadata.chd"] = "no_cd_metadata"
    write_chd(out / "track1_mode1.chd", a, meta_overrides={1: {"type": "MODE1_RAW"}})
    expected["refused"]["track1_mode1.chd"] = "track1_not_mode2_raw"
    write_chd(out / "stored_pregap.chd", a,
              meta_overrides={1: {"pregap": 150, "pgtype": "VMODE2_RAW"}})
    expected["refused"]["stored_pregap.chd"] = "track1_stored_pregap"
    write_chd(out / "virtual_pregap.chd", a,
              meta_overrides={1: {"pregap": 150, "pgtype": "MODE2_RAW"}})
    expected["refused"]["virtual_pregap.chd"] = "track1_virtual_pregap"

    # Hunk 2 as stored deflate: find one sector byte of it inside the block
    # and change it. Inflate still succeeds; the CRC16 of the hunk does not.
    write_chd(out / "bad_block_crc.chd", a, stored_hunk=2)
    bad = bytearray((out / "bad_block_crc.chd").read_bytes())
    hunk2 = b"".join(f for f in logical_frames(a))[2 * HUNK:3 * HUNK]
    marker = hunk2[16:16 + 64]  # first data bytes of hunk 2's first sector
    at = bytes(bad).find(marker)
    if at < 0:
        print("could not locate hunk 2's stored bytes", file=sys.stderr)
        return 1
    bad[at + 8] ^= 0xFF
    (out / "bad_block_crc.chd").write_bytes(bytes(bad))
    expected["refused"]["bad_block_crc.chd"] = "damaged_block"

    (out / "expected.json").write_text(json.dumps(expected, indent=2, sort_keys=True) + "\n",
                                       encoding="ascii")
    for p in sorted(out.glob("*.chd")):
        print(f"{p.name:24} {p.stat().st_size:8d} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
