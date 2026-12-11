#!/usr/bin/env python3
"""Make, check and read ext2 disk images on the host (no root, no e2fsprogs needed).

  ext2img.py mkfs IMAGE --size BYTES [--block-size 1024|2048|4096] [--inode-size 128|256]
                        [--populate]          deterministic image (fixed UUID and times)
  ext2img.py check IMAGE [--expect-clean]     consistency check, like a small fsck -n
  ext2img.py cat IMAGE PATH                   file contents to stdout
  ext2img.py ls IMAGE PATH                    directory entries

`--populate` adds files whose contents the QEMU ext2 tests check (see POPULATE below).
The check covers: superblock and group counts, block and inode bitmaps against what the
inodes and directories really use, blocks used twice, i_blocks, directory entries,
"." and "..", link counts, and (with --expect-clean) the clean-unmount flag.
Exit status 0 = consistent; 1 = problems (printed one per line).
"""
import argparse
import os
import stat
import struct
import sys

SB_OFF = 1024
MAGIC = 0xEF53
ROOT_INO = 2
FIRST_INO = 11
INCOMPAT_FILETYPE = 0x2
RO_COMPAT_SPARSE = 0x1
RO_COMPAT_LARGE_FILE = 0x2
S_IFMT, S_IFDIR, S_IFREG, S_IFLNK = 0o170000, 0o040000, 0o100000, 0o120000
FT = {S_IFREG: 1, S_IFDIR: 2, S_IFLNK: 7}
FIXED_TIME = 1700000000
STATE_VALID = 1


def pattern(seed, n):
    """Deterministic file bytes shared with tests/vm/test_ext2.c (byte i = (i*seed + 7) & 255)."""
    return bytes(((i * seed + 7) & 0xFF) for i in range(n))


# name -> (kind, data or target); sizes chosen to reach single and double indirect blocks
POPULATE = [
    ("hello.txt", "file", b"hello from the host\n"),
    ("data", "dir", None),
    ("data/indirect.bin", "file", pattern(31, 300 * 1024)),
    ("data/fast-link", "link", b"indirect.bin"),
    ("data/slow-link", "link", b"/data/" + b"x" * 90 + b"/../indirect.bin"),
]


class Image:
    def __init__(self, raw):
        self.raw = raw
        sb = raw[SB_OFF:SB_OFF + 1024]
        if len(sb) < 1024 or struct.unpack_from("<H", sb, 56)[0] != MAGIC:
            raise ValueError("no ext2 superblock")
        (self.inodes_count, self.blocks_count, _, self.free_blocks, self.free_inodes,
         self.first_data_block, log_bs) = struct.unpack_from("<7I", sb, 0)
        self.bs = 1024 << log_bs
        self.bpg, _, self.ipg = struct.unpack_from("<3I", sb, 32)
        self.state = struct.unpack_from("<H", sb, 58)[0]
        self.rev = struct.unpack_from("<I", sb, 76)[0]
        self.inode_size = struct.unpack_from("<H", sb, 88)[0] if self.rev else 128
        self.first_ino = struct.unpack_from("<I", sb, 84)[0] if self.rev else FIRST_INO
        self.incompat = struct.unpack_from("<I", sb, 96)[0] if self.rev else 0
        self.ro_compat = struct.unpack_from("<I", sb, 100)[0] if self.rev else 0
        self.groups = -(-(self.blocks_count - self.first_data_block) // self.bpg)
        gdt = (self.first_data_block + 1) * self.bs
        self.gd = [struct.unpack_from("<3I3H", raw, gdt + 32 * g) for g in range(self.groups)]

    def block(self, b):
        return self.raw[b * self.bs:(b + 1) * self.bs]

    def inode(self, ino):
        g, i = divmod(ino - 1, self.ipg)
        off = self.gd[g][2] * self.bs + i * self.inode_size
        return self.raw[off:off + 128]

    def blocks_of(self, ino):
        """({file block: disk block} without holes, [indirect blocks]) of an inode."""
        ib = self.inode(ino)
        ptrs = struct.unpack_from("<15I", ib, 40)
        mode = struct.unpack_from("<H", ib, 0)[0]
        if mode & S_IFMT == S_IFLNK and self.i_blocks(ino) == 0:
            return {}, []  # fast symlink: the target lives in the pointers
        data = {i: b for i, b in enumerate(ptrs[:12]) if b}
        meta, per = [], self.bs // 4
        stack, base = [], 12
        for level, b in ((1, ptrs[12]), (2, ptrs[13]), (3, ptrs[14])):
            if b:
                stack.append((b, level, base))
            base += per ** level
        while stack:  # (indirect block, level, first file block it maps)
            b, level, first = stack.pop()
            if b < self.first_data_block or b >= self.blocks_count:
                raise ValueError("inode %d points to block %d outside the filesystem" % (ino, b))
            meta.append(b)
            for i, p in enumerate(struct.unpack_from("<%dI" % per, self.block(b))):
                if p and level == 1:
                    data[first + i] = p
                elif p:
                    stack.append((p, level - 1, first + i * per ** (level - 1)))
        return data, meta

    def i_blocks(self, ino):
        return struct.unpack_from("<I", self.inode(ino), 28)[0]

    def size(self, ino):
        ib = self.inode(ino)
        size = struct.unpack_from("<I", ib, 4)[0]
        if struct.unpack_from("<H", ib, 0)[0] & S_IFMT == S_IFREG:
            size |= struct.unpack_from("<I", ib, 108)[0] << 32
        return size

    def read(self, ino):
        ib = self.inode(ino)
        size = self.size(ino)
        mode = struct.unpack_from("<H", ib, 0)[0]
        if mode & S_IFMT == S_IFLNK and self.i_blocks(ino) == 0:
            return ib[40:40 + size]
        data, _ = self.blocks_of(ino)
        out = bytearray()
        for i in range(-(-size // self.bs)):
            b = data.get(i, 0)
            out += self.block(b) if b else bytes(self.bs)
        return bytes(out[:size])

    def entries(self, ino):
        """[(name, ino, file_type, block, offset)] of a directory; raises on bad records."""
        raw = self.read(ino)
        out = []
        for base in range(0, len(raw), self.bs):
            off = 0
            while off < self.bs:
                e_ino, rec, nlen, ftype = struct.unpack_from("<IHBB", raw, base + off)
                if rec < 8 or rec % 4 or off + rec > self.bs or nlen + 8 > rec:
                    raise ValueError("bad directory record in inode %d at %d" % (ino, base + off))
                if e_ino:
                    name = raw[base + off + 8:base + off + 8 + nlen].decode("utf-8", "replace")
                    out.append((name, e_ino, ftype, base // self.bs, off))
                off += rec
        return out

    def lookup(self, path):
        ino = ROOT_INO
        for part in [p for p in path.split("/") if p]:
            match = [e for e in self.entries(ino) if e[0] == part]
            if not match:
                raise FileNotFoundError(path)
            ino = match[0][1]
        return ino


def bit(bitmap, i):
    return (bitmap[i >> 3] >> (i & 7)) & 1


class Checker:
    def __init__(self, img):
        self.img = img
        self.problems = []
        self.owner = {}  # block -> who uses it

    def bad(self, msg):
        self.problems.append(msg)

    def claim(self, b, who):
        img = self.img
        if b < img.first_data_block or b >= img.blocks_count:
            self.bad("%s uses block %d outside the filesystem" % (who, b))
        elif b in self.owner:
            self.bad("block %d used by both %s and %s" % (b, self.owner[b], who))
        else:
            self.owner[b] = who

    def has_super(self, g):
        if not self.img.ro_compat & RO_COMPAT_SPARSE or g <= 1:
            return True
        for p in (3, 5, 7):
            n = p
            while n < g:
                n *= p
            if n == g:
                return True
        return False

    def claim_metadata(self):
        img = self.img
        gdt_blocks = -(-img.groups * 32 // img.bs)
        for g, (bb, ib, it, _, _, _) in enumerate(img.gd):
            start = img.first_data_block + g * img.bpg
            if self.has_super(g):
                for b in range(start, start + 1 + gdt_blocks):
                    self.claim(b, "superblock/GDT of group %d" % g)
            self.claim(bb, "block bitmap %d" % g)
            self.claim(ib, "inode bitmap %d" % g)
            for b in range(it, it + img.ipg * img.inode_size // img.bs):
                self.claim(b, "inode table %d" % g)

    def used_inodes(self):
        img = self.img
        used = []
        for ino in range(1, img.inodes_count + 1):
            ib = img.inode(ino)
            links, dtime = struct.unpack_from("<H", ib, 26)[0], struct.unpack_from("<I", ib, 20)[0]
            if ino >= img.first_ino and links > 0:
                used.append(ino)
            elif ino >= img.first_ino and dtime == 0 and struct.unpack_from("<H", ib, 0)[0]:
                self.bad("inode %d has mode but 0 links and no deletion time" % ino)
        return [ROOT_INO] + used

    def check_inode(self, ino):
        img = self.img
        try:
            data, meta = img.blocks_of(ino)
        except ValueError as e:
            self.bad(str(e))
            return
        for b in meta:
            self.claim(b, "indirect block of inode %d" % ino)
        for i, b in sorted(data.items()):
            self.claim(b, "inode %d block %d" % (ino, i))
        nblocks = len(meta) + len(data)
        acl = struct.unpack_from("<I", img.inode(ino), 104)[0]
        if acl:
            self.claim(acl, "xattr block of inode %d" % ino)
            nblocks += 1
        if img.i_blocks(ino) != nblocks * (img.bs // 512):
            self.bad("inode %d: i_blocks %d, counted %d" % (ino, img.i_blocks(ino),
                                                           nblocks * (img.bs // 512)))
        size = img.size(ino)
        if data and max(data) >= -(-size // img.bs):
            self.bad("inode %d has blocks past its size %d" % (ino, size))

    def check_tree(self, inodes):
        img = self.img
        refs = {ino: 0 for ino in inodes}
        for ino in inodes:
            mode = struct.unpack_from("<H", img.inode(ino), 0)[0]
            if mode & S_IFMT != S_IFDIR:
                continue
            if img.size(ino) % img.bs:
                self.bad("directory %d size is not a multiple of the block size" % ino)
            try:
                ents = img.entries(ino)
            except ValueError as e:
                self.bad(str(e))
                continue
            names = [e[0] for e in ents]
            if names[:2] != [".", ".."] or ents[0][1] != ino:
                self.bad("directory %d does not start with . and .." % ino)
            for name, child, ftype, _, _ in ents:
                if child not in refs:
                    self.bad("directory %d entry %r points to unused inode %d" % (ino, name, child))
                    continue
                if name != ".":
                    refs[child] += 1
                if name not in (".", "..") and img.incompat & INCOMPAT_FILETYPE:
                    cmode = struct.unpack_from("<H", img.inode(child), 0)[0] & S_IFMT
                    if FT.get(cmode, 0) != ftype:
                        self.bad("entry %r in %d has file type %d" % (name, ino, ftype))
            for name, child, _, _, _ in ents:
                if name == "." and child in refs:
                    refs[child] += 1
        for ino, n in refs.items():
            links = struct.unpack_from("<H", img.inode(ino), 26)[0]
            if links != n:
                self.bad("inode %d: link count %d, found %d references" % (ino, links, n))

    def check_bitmaps(self, inodes):
        img = self.img
        total_free_b = total_free_i = 0
        inode_set = set(inodes) | set(range(1, img.first_ino))
        for g, (bb, ib, _, free_b, free_i, dirs) in enumerate(img.gd):
            bmap, imap = img.block(bb), img.block(ib)
            first = img.first_data_block + g * img.bpg
            count = min(img.bpg, img.blocks_count - first)
            nfree = 0
            for i in range(count):
                used = bit(bmap, i)
                nfree += 1 - used
                if used != (first + i in self.owner):
                    what = "free but used" if not used else "marked used but unused"
                    self.bad("block %d %s" % (first + i, what))
            if nfree != free_b:
                self.bad("group %d: free block count %d, bitmap says %d" % (g, free_b, nfree))
            total_free_b += nfree
            ifree = ndirs = 0
            for i in range(img.ipg):
                ino = g * img.ipg + i + 1
                used = bit(imap, i)
                ifree += 1 - used
                if used != (ino in inode_set):
                    self.bad("inode %d bitmap %d but in use %d" % (ino, used, ino in inode_set))
                mode = struct.unpack_from("<H", img.inode(ino), 0)[0]
                if ino in inodes and mode & S_IFMT == S_IFDIR:
                    ndirs += 1
            if ifree != free_i:
                self.bad("group %d: free inode count %d, bitmap says %d" % (g, free_i, ifree))
            if ndirs != dirs:
                self.bad("group %d: directory count %d, found %d" % (g, dirs, ndirs))
            total_free_i += ifree
        if total_free_b != img.free_blocks or total_free_i != img.free_inodes:
            self.bad("superblock free counts %d/%d, groups say %d/%d" % (
                img.free_blocks, img.free_inodes, total_free_b, total_free_i))

    def run(self, expect_clean):
        self.claim_metadata()
        inodes = self.used_inodes()
        for ino in inodes:
            self.check_inode(ino)
        self.check_tree(inodes)
        self.check_bitmaps(inodes)
        if expect_clean and self.img.state != STATE_VALID:
            self.bad("not cleanly unmounted (state %d)" % self.img.state)
        return self.problems


class Builder:
    """Writes a fresh ext2 rev 1 image group by group (no sparse_super: every group has a
    superblock and GDT copy)."""

    def __init__(self, size, bs, isz):
        self.bs, self.isz = bs, isz
        self.blocks = size // bs
        self.first = 1 if bs == 1024 else 0
        self.bpg = 8 * bs
        self.groups = -(-(self.blocks - self.first) // self.bpg)
        per_block = bs // isz
        want = max(16, size // 8192 // self.groups)
        self.ipg = min(8 * bs, -(-want // per_block) * per_block)
        self.gdt_blocks = -(-self.groups * 32 // bs)
        self.raw = bytearray(self.blocks * bs)
        self.used = set()
        self.inode_used = set(range(1, FIRST_INO))
        self.dirs = {}
        self.layout()

    def layout(self):
        self.gd = []
        for g in range(self.groups):
            start = self.first + g * self.bpg
            bb = start + 1 + self.gdt_blocks
            it = bb + 2
            itb = self.ipg * self.isz // self.bs
            self.used.update(range(start, it + itb))
            self.gd.append([bb, bb + 1, it])
        if self.gd[-1][2] + self.ipg * self.isz // self.bs > self.blocks:
            raise SystemExit("image too small for its last group; pick another size")

    def alloc(self):
        for b in range(self.first, self.blocks):
            if b not in self.used:
                self.used.add(b)
                return b
        raise SystemExit("image full")

    def put_inode(self, ino, mode, links, size, ptrs, nblocks):
        g, i = divmod(ino - 1, self.ipg)
        off = self.gd[g][2] * self.bs + i * self.isz
        t = FIXED_TIME
        struct.pack_into("<HHIIIIIHHII", self.raw, off, mode, 0, size & 0xFFFFFFFF, t, t, t, 0,
                         0, links, nblocks * (self.bs // 512), 0)
        struct.pack_into("<15I", self.raw, off + 40, *ptrs)
        if mode & S_IFMT == S_IFREG:
            struct.pack_into("<I", self.raw, off + 108, size >> 32)
        if self.isz > 128:
            struct.pack_into("<H", self.raw, off + 128, 32)  # i_extra_isize, like mke2fs
        self.inode_used.add(ino)

    def write_data(self, data):
        """Stores `data` in new blocks; returns (15 pointers, blocks used incl. indirect)."""
        per, n = self.bs // 4, -(-len(data) // self.bs)
        blocks = []
        for i in range(n):
            b = self.alloc()
            chunk = data[i * self.bs:(i + 1) * self.bs]
            self.raw[b * self.bs:b * self.bs + len(chunk)] = chunk
            blocks.append(b)
        ptrs, count = blocks[:12] + [0] * (12 - min(12, n)), n
        rest = blocks[12:]

        def indirect(items, level):
            nonlocal count
            b = self.alloc()
            count += 1
            span = per ** (level - 1)
            kids = items if level == 1 else [indirect(items[i:i + span], level - 1)
                                             for i in range(0, len(items), span)]
            struct.pack_into("<%dI" % len(kids), self.raw, b * self.bs, *kids)
            return b

        for level in (1, 2, 3):
            take = rest[:per ** level]
            rest = rest[per ** level:]
            ptrs.append(indirect(take, level) if take else 0)
        if rest:
            raise SystemExit("file too big")
        return ptrs, count

    def new_ino(self):
        ino = max(self.inode_used) + 1
        if ino > self.ipg * self.groups:
            raise SystemExit("out of inodes")
        self.inode_used.add(ino)
        return ino

    def dir_blocks(self, entries):
        out = bytearray()
        blk = bytearray(self.bs)
        off, last_off = 0, -1
        for name, ino, ftype in entries:
            nb = name.encode()
            need = (8 + len(nb) + 3) & ~3
            if off + need > self.bs:
                struct.pack_into("<H", blk, last_off + 4, self.bs - last_off)
                out += blk
                blk = bytearray(self.bs)
                off = 0
            struct.pack_into("<IHBB", blk, off, ino, need, len(nb), ftype)
            blk[off + 8:off + 8 + len(nb)] = nb
            last_off = off
            off += need
        struct.pack_into("<H", blk, last_off + 4, self.bs - last_off)
        out += blk
        return bytes(out)

    def add_entry(self, parent, name, ino, ftype):
        self.dirs[parent].append((name, ino, ftype))

    def finish_dirs(self):
        for ino, entries in self.dirs.items():
            nsub = sum(1 for e in entries[2:] if e[2] == 2)
            raw = self.dir_blocks(entries)
            ptrs, n = self.write_data(raw)
            mode = S_IFDIR | (0o700 if entries[2:3] == [] and ino == FIRST_INO else 0o755)
            self.put_inode(ino, mode, 2 + nsub, len(raw), ptrs, n)

    def add_tree_item(self, names, path, kind, data, mode=0o644):
        parent, _, name = path.rpartition("/")
        ino = self.new_ino()
        if kind == "dir":
            self.dirs[ino] = [(".", ino, 2), ("..", names[parent], 2)]
            names[path] = ino
            self.add_entry(names[parent], name, ino, 2)
        elif kind == "file":
            ptrs, n = self.write_data(data)
            self.put_inode(ino, S_IFREG | mode, 1, len(data), ptrs, n)
            self.add_entry(names[parent], name, ino, 1)
        elif len(data) < 60:
            ptrs = list(struct.unpack("<15I", data.ljust(60, b"\0")))
            self.put_inode(ino, S_IFLNK | 0o777, 1, len(data), ptrs, 0)
            self.add_entry(names[parent], name, ino, 7)
        else:
            ptrs, n = self.write_data(data)
            self.put_inode(ino, S_IFLNK | 0o777, 1, len(data), ptrs, n)
            self.add_entry(names[parent], name, ino, 7)

    def populate(self):
        names = {"": ROOT_INO}
        for path, kind, data in POPULATE:
            self.add_tree_item(names, path, kind, data)

    def populate_dir(self, root_dir):
        names = {"": ROOT_INO}
        for cur, dirs, files in os.walk(root_dir):
            dirs.sort()
            files.sort()
            rel = os.path.relpath(cur, root_dir)
            prefix = "" if rel == "." else rel.replace(os.sep, "/") + "/"
            for d in dirs:
                full = os.path.join(cur, d)
                if os.path.islink(full):
                    self.add_tree_item(names, prefix + d, "link", os.readlink(full).encode())
                else:
                    self.add_tree_item(names, prefix + d, "dir", None)
            for fn in files:
                full = os.path.join(cur, fn)
                if os.path.islink(full):
                    self.add_tree_item(names, prefix + fn, "link", os.readlink(full).encode())
                else:
                    st = os.lstat(full)
                    mode = 0o755 if (st.st_mode & 0o111) else 0o644
                    with open(full, "rb") as f:
                        self.add_tree_item(names, prefix + fn, "file", f.read(), mode)

    def bitmaps_and_super(self):
        free_b_total = free_i_total = 0
        gdt = bytearray()
        for g, (bb, ib, it) in enumerate(self.gd):
            start = self.first + g * self.bpg
            count = min(self.bpg, self.blocks - start)
            bmap = bytearray(self.bs)
            free_b = 0
            for i in range(8 * self.bs):
                if i >= count or start + i in self.used:
                    bmap[i >> 3] |= 1 << (i & 7)
                else:
                    free_b += 1
            imap = bytearray(self.bs)
            free_i = 0
            dirs = sum(1 for d in self.dirs if (d - 1) // self.ipg == g)
            for i in range(8 * self.bs):
                if i >= self.ipg or g * self.ipg + i + 1 in self.inode_used:
                    imap[i >> 3] |= 1 << (i & 7)
                else:
                    free_i += 1
            self.raw[bb * self.bs:(bb + 1) * self.bs] = bmap
            self.raw[ib * self.bs:(ib + 1) * self.bs] = imap
            gdt += struct.pack("<3I3H14x", bb, ib, it, free_b, free_i, dirs)
            free_b_total += free_b
            free_i_total += free_i
        for g in range(self.groups):
            start = self.first + g * self.bpg
            sb_at = SB_OFF if g == 0 else start * self.bs
            self.raw[sb_at:sb_at + 1024] = self.superblock(g, free_b_total, free_i_total)
            gdt_at = (start + 1) * self.bs
            self.raw[gdt_at:gdt_at + len(gdt)] = gdt

    def superblock(self, g, free_b, free_i):
        sb = bytearray(1024)
        log = {1024: 0, 2048: 1, 4096: 2}[self.bs]
        struct.pack_into("<13I", sb, 0, self.ipg * self.groups, self.blocks, 0, free_b, free_i,
                         self.first, log, log, self.bpg, self.bpg, self.ipg, 0, FIXED_TIME)
        struct.pack_into("<HhHHHHIIII", sb, 52, 0, -1, MAGIC, STATE_VALID, 1, 0, FIXED_TIME, 0,
                         0, 1)
        struct.pack_into("<IHHIII", sb, 84, FIRST_INO, self.isz, g, 0, INCOMPAT_FILETYPE, 0)
        sb[104:120] = bytes(range(0x10, 0x20))  # fixed UUID
        sb[120:126] = b"fastix"
        return bytes(sb)

    def build(self, populate, from_dir=None):
        self.dirs[ROOT_INO] = [(".", ROOT_INO, 2), ("..", ROOT_INO, 2)]
        lf = FIRST_INO
        self.inode_used.add(lf)
        self.dirs[lf] = [(".", lf, 2), ("..", ROOT_INO, 2)]
        self.add_entry(ROOT_INO, "lost+found", lf, 2)
        if populate:
            self.populate()
        if from_dir:
            self.populate_dir(from_dir)
        self.finish_dirs()
        self.bitmaps_and_super()
        return bytes(self.raw)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    mk = sub.add_parser("mkfs")
    mk.add_argument("image")
    mk.add_argument("--size", type=int, required=True)
    mk.add_argument("--block-size", type=int, default=1024, choices=(1024, 2048, 4096))
    mk.add_argument("--inode-size", type=int, default=256, choices=(128, 256))
    mk.add_argument("--populate", action="store_true")
    mk.add_argument("--from-dir", default=None)
    ck = sub.add_parser("check")
    ck.add_argument("image")
    ck.add_argument("--expect-clean", action="store_true")
    for name in ("cat", "ls"):
        p = sub.add_parser(name)
        p.add_argument("image")
        p.add_argument("path")
    args = ap.parse_args()

    if args.cmd == "mkfs":
        raw = Builder(args.size, args.block_size, args.inode_size).build(args.populate,
                                                                         args.from_dir)
        with open(args.image, "wb") as f:
            f.write(raw)
        return 0
    with open(args.image, "rb") as f:
        img = Image(f.read())
    if args.cmd == "check":
        problems = Checker(img).run(args.expect_clean)
        for p in problems:
            print("ext2img check: " + p)
        if not problems:
            print("ext2img check: OK (%d blocks of %d bytes, %d free; %d inodes, %d free)" % (
                img.blocks_count, img.bs, img.free_blocks, img.inodes_count, img.free_inodes))
        return 1 if problems else 0
    ino = img.lookup(args.path)
    if args.cmd == "cat":
        sys.stdout.buffer.write(img.read(ino))
    else:
        for name, child, ftype, _, _ in img.entries(ino):
            print("%8d %d %s" % (child, ftype, name))
    return 0


if __name__ == "__main__":
    sys.exit(main())
