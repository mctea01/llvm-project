#!/usr/bin/env python3
"""Compare llvm-armasm64 with Microsoft armasm64.

Every case in the cases directory is assembled by both assemblers with the
same options. The two objects are read back, reduced to the parts that must
match (sections, their bytes, relocations, external symbols) and compared
line by line. CodeView data is compared separately, so a difference there
is reported without failing the case.

A case is a .asm file whose leading comment lines may hold:
  ; ARGS: <options>   one variant per ARGS line (none means no options).
                      {dir} is the case directory, {lst} the listing file.
  ; EXPECT: fail      both assemblers must reject the file.
  ; PREPROCESS        run the C preprocessor first (for Windows SDK headers).

Everything the run produced is kept in the output directory and zipped, so
it can be sent back for review.
"""

import argparse
import difflib
import glob
import os
import shlex
import shutil
import struct
import subprocess
import sys

IMAGE_SCN_LNK_COMDAT = 0x1000
IMAGE_SCN_CNT_UNINITIALIZED_DATA = 0x80
SELECT_ASSOCIATIVE = 5
CLASS_EXTERNAL = 2
CLASS_STATIC = 3
CLASS_WEAK_EXTERNAL = 105
SKIP_SECTIONS = {".debug$S", ".debug$T", ".debug$P", ".debug$F"}
SKIP_SYMBOLS = {"@comp.id", "@feat.00", "@vol.md"}


class Coff:
    """A minimal reader for COFF object files."""

    def __init__(self, path):
        with open(path, "rb") as f:
            self.data = f.read()
        d = self.data
        if len(d) < 20:
            raise ValueError("file too short")
        (self.machine, nsec, _, symptr, nsym, optsize, _) = struct.unpack_from(
            "<HHIIIHH", d, 0)
        if self.machine == 0 and nsec == 0xFFFF:
            raise ValueError("big object files are not supported")
        self.strtab = symptr + nsym * 18
        self.sections = []
        off = 20 + optsize
        for i in range(nsec):
            raw = d[off:off + 8]
            (vsize, vaddr, rawsize, rawptr, relptr, _, nrel, _,
             chars) = struct.unpack_from("<IIIIIIHHI", d, off + 8)
            name = raw.rstrip(b"\0").decode("utf-8", "replace")
            if name.startswith("/"):
                name = self.string(int(name[1:]))
            sec = {
                "index": i + 1, "name": name, "size": rawsize,
                "chars": chars, "relocs": [], "data": b"",
                "key": "", "selection": 0, "assoc": 0, "id": name,
            }
            if not chars & IMAGE_SCN_CNT_UNINITIALIZED_DATA and rawptr:
                sec["data"] = d[rawptr:rawptr + rawsize]
            for r in range(nrel):
                va, symidx, rtype = struct.unpack_from("<IIH", d,
                                                       relptr + r * 10)
                sec["relocs"].append((va, symidx, rtype))
            self.sections.append(sec)
            off += 40
        self.symbols = {}
        i = 0
        while i < nsym:
            o = symptr + i * 18
            raw = d[o:o + 8]
            if raw[:4] == b"\0\0\0\0":
                name = self.string(struct.unpack_from("<I", d, o + 4)[0])
            else:
                name = raw.rstrip(b"\0").decode("utf-8", "replace")
            value, secnum, stype, sclass, naux = struct.unpack_from(
                "<IhHBB", d, o + 8)
            sym = {"index": i, "name": name, "value": value,
                   "secnum": secnum, "type": stype, "class": sclass,
                   "naux": naux, "aux": d[o + 18:o + 18 + naux * 18],
                   "secdef": False}
            if (sclass == CLASS_STATIC and value == 0 and naux and
                    0 < secnum <= len(self.sections) and
                    self.sections[secnum - 1]["name"] == name):
                sym["secdef"] = True
                (_, _, _, _, number, sel) = struct.unpack_from(
                    "<IHHIHB", sym["aux"], 0)
                sec = self.sections[secnum - 1]
                sec["selection"] = sel
                if sel == SELECT_ASSOCIATIVE:
                    sec["assoc"] = number
            self.symbols[i] = sym
            i += 1 + naux
        # The COMDAT key is the first other symbol defined in the section.
        for sym in sorted(self.symbols.values(), key=lambda s: s["index"]):
            n = sym["secnum"]
            if 0 < n <= len(self.sections) and not sym["secdef"]:
                sec = self.sections[n - 1]
                if (sec["chars"] & IMAGE_SCN_LNK_COMDAT and not sec["key"] and
                        sym["class"] != 103):
                    sec["key"] = sym["name"]
        for sec in self.sections:
            if sec["assoc"] and sec["assoc"] <= len(self.sections):
                sec["key"] = self.sections[sec["assoc"] - 1]["key"]
        seen = {}
        for sec in self.sections:
            ident = sec["name"]
            if sec["chars"] & IMAGE_SCN_LNK_COMDAT:
                ident += "[" + sec["key"] + "]"
            seen[ident] = seen.get(ident, 0) + 1
            if seen[ident] > 1:
                ident += "#%d" % seen[ident]
            sec["id"] = ident

    def string(self, off):
        d = self.data
        start = self.strtab + off
        end = d.find(b"\0", start)
        if end < 0:
            end = len(d)
        return d[start:end].decode("utf-8", "replace")

    def section_of(self, sym):
        n = sym["secnum"]
        if n == 0:
            return "UNDEF"
        if n == -1:
            return "ABS"
        if n == -2:
            return "DEBUG"
        if 0 < n <= len(self.sections):
            return self.sections[n - 1]["id"]
        return "?%d" % n

    def target(self, symidx):
        sym = self.symbols.get(symidx)
        if sym is None:
            return "?sym%d" % symidx
        if sym["secdef"]:
            return "[section %s]" % self.section_of(sym)
        if sym["class"] in (CLASS_EXTERNAL, CLASS_WEAK_EXTERNAL):
            return sym["name"]
        return "[local %s+0x%X]" % (self.section_of(sym), sym["value"])


def hexdump(data, indent):
    lines = []
    for o in range(0, len(data), 16):
        chunk = data[o:o + 16]
        words = [chunk[k:k + 4].hex() for k in range(0, len(chunk), 4)]
        lines.append("%s%08X %s" % (indent, o, " ".join(words)))
    return lines


def normalize_core(c):
    out = ["machine 0x%04X" % c.machine]
    for sec in sorted(c.sections, key=lambda s: s["id"]):
        if sec["name"] in SKIP_SECTIONS:
            continue
        head = "section %s chars=0x%08X size=0x%X" % (sec["id"], sec["chars"],
                                                      sec["size"])
        if sec["chars"] & IMAGE_SCN_LNK_COMDAT:
            head += " selection=%d" % sec["selection"]
        out.append(head)
        out += hexdump(sec["data"], "  data ")
        for va, symidx, rtype in sorted(sec["relocs"]):
            out.append("  reloc %08X type=0x%X %s" % (va, rtype,
                                                      c.target(symidx)))
    syms = []
    for sym in c.symbols.values():
        if sym["name"] in SKIP_SYMBOLS:
            continue
        if sym["class"] == CLASS_EXTERNAL:
            syms.append("symbol %s section=%s value=0x%X type=0x%X" % (
                sym["name"], c.section_of(sym), sym["value"], sym["type"]))
        elif sym["class"] == CLASS_WEAK_EXTERNAL:
            tag, chars = struct.unpack_from("<II", sym["aux"], 0)
            default = c.symbols.get(tag)
            syms.append("weak %s default=%s search=%d" % (
                sym["name"], default["name"] if default else "?", chars))
    return out + sorted(syms)


def cstr(data):
    return data.split(b"\0")[0].decode("utf-8", "replace")


def where(c, relocs, pos, off):
    """The section and offset that a SECREL relocation at pos points to."""
    symidx = relocs.get(pos)
    if symidx is None or symidx not in c.symbols:
        return "?+0x%X" % off
    sym = c.symbols[symidx]
    base = 0 if sym["secdef"] else sym["value"]
    return "%s+0x%X" % (c.section_of(sym), base + off)


def describe_record(c, sec, relocs, rkind, rec, pos):
    """One line for a CodeView symbol record; pos is where rec starts."""
    try:
        if rkind in (0x110F, 0x1110, 0x1146, 0x1147):
            # S_LPROC32, S_GPROC32 and their _ID forms.
            (_, _, _, size, dbgstart, dbgend, ftype, off, _,
             flags) = struct.unpack_from("<IIIIIIIIHB", rec, 0)
            return ("cv proc 0x%04X %s at %s size=0x%X dbg=0x%X-0x%X "
                    "type=0x%X flags=0x%X" % (
                        rkind, cstr(rec[35:]), where(c, relocs, pos + 28, off),
                        size, dbgstart, dbgend, ftype, flags))
        if rkind == 0x0006:
            return "cv end"
        if rkind == 0x1105:
            off, _, flags = struct.unpack_from("<IHB", rec, 0)
            return "cv label %s at %s flags=0x%X" % (
                cstr(rec[7:]), where(c, relocs, pos, off), flags)
        if rkind in (0x110C, 0x110D):
            ftype, off = struct.unpack_from("<II", rec, 0)
            kind = "ldata" if rkind == 0x110C else "gdata"
            return "cv %s %s at %s type=0x%X" % (
                kind, cstr(rec[10:]), where(c, relocs, pos + 4, off), ftype)
        if rkind == 0x110E:
            flags, off = struct.unpack_from("<II", rec, 0)
            return "cv pub %s at %s flags=0x%X" % (
                cstr(rec[10:]), where(c, relocs, pos + 4, off), flags)
    except struct.error:
        pass
    text = rec[:256].hex()
    words = " ".join(text[k:k + 8] for k in range(0, len(text), 8))
    printable = "".join(chr(b) if 32 <= b < 127 else "." for b in rec[:256])
    return "cv record 0x%04X len=%d %s |%s|" % (rkind, len(rec), words,
                                                printable)


def describe_types(d):
    """One line for each type record of a .debug$T section."""
    out = []
    o = 4
    index = 0x1000
    while o + 4 <= len(d):
        reclen, kind = struct.unpack_from("<HH", d, o)
        rec = d[o + 4:o + 2 + reclen]
        line = None
        try:
            if kind == 0x1201:
                (count,) = struct.unpack_from("<I", rec, 0)
                args = struct.unpack_from("<%dI" % count, rec, 4)
                line = "arglist (%s)" % ", ".join("0x%X" % a for a in args)
            elif kind == 0x1008:
                rv, cc, attr, nparm, arglist = struct.unpack_from(
                    "<IBBHI", rec, 0)
                line = ("procedure return=0x%X call=%d attr=0x%X params=%d "
                        "arglist=0x%X" % (rv, cc, attr, nparm, arglist))
        except struct.error:
            pass
        if line is None:
            text = rec[:512].hex()
            words = " ".join(text[k:k + 8] for k in range(0, len(text), 8))
            printable = "".join(chr(b) if 32 <= b < 127 else "."
                                for b in rec[:512])
            line = "record 0x%04X len=%d %s |%s|" % (kind, len(rec), words,
                                                    printable)
        out.append("cv type 0x%X %s" % (index, line))
        index += 1
        o += 2 + reclen
    return out


def normalize_cv(c):
    """Read the CodeView records and line tables of all .debug$S sections."""
    out = []
    checksums = {}
    strings = b""
    lines = []
    for sec in c.sections:
        if sec["name"] != ".debug$S" or len(sec["data"]) < 4:
            continue
        d = sec["data"]
        relocs = {va: symidx for va, symidx, _ in sec["relocs"]}
        o = 4
        while o + 8 <= len(d):
            kind, length = struct.unpack_from("<II", d, o)
            body = o + 8
            end = body + length
            if kind == 0xF1:
                r = body
                while r + 4 <= end:
                    reclen, rkind = struct.unpack_from("<HH", d, r)
                    rec = d[r + 4:r + 2 + reclen]
                    if rkind == 0x1101:
                        name = rec[4:].split(b"\0")[0].decode("utf-8",
                                                              "replace")
                        out.append("cv objname %s" % os.path.basename(
                            name.replace("\\", "/")))
                    elif rkind == 0x113C:
                        flags, machine = struct.unpack_from("<IH", rec, 0)
                        out.append("cv compile3 language=%d flags=0x%X "
                                   "machine=0x%X" % (flags & 0xFF, flags >> 8,
                                                     machine))
                    else:
                        out.append(describe_record(c, sec, relocs, rkind,
                                                   rec, r + 4))
                    r += 2 + reclen
            elif kind == 0xF3:
                strings = d[body:end]
            elif kind == 0xF4:
                f = body
                while f + 6 <= end:
                    stroff, size, ckind = struct.unpack_from("<IBB", d, f)
                    checksums[f - body] = (stroff, ckind)
                    f += (6 + size + 3) & ~3
            elif kind == 0xF2:
                symidx = relocs.get(body)
                base = "?"
                if symidx is not None and symidx in c.symbols:
                    sym = c.symbols[symidx]
                    base = c.section_of(sym)
                    baseoff = 0 if sym["secdef"] else sym["value"]
                else:
                    baseoff = 0
                offcon, segcon, flags, cbcon = struct.unpack_from(
                    "<IHHI", d, body)
                baseoff += offcon
                f = body + 12
                while f + 12 <= end:
                    fileid, nlines, cbblock = struct.unpack_from("<III", d, f)
                    for k in range(nlines):
                        loff, linfo = struct.unpack_from("<II", d,
                                                         f + 12 + k * 8)
                        lines.append((base, baseoff + loff, fileid,
                                      linfo & 0xFFFFFF))
                    f += cbblock
            o = (end + 3) & ~3

    for sec in c.sections:
        if sec["name"] == ".debug$T" and len(sec["data"]) >= 4:
            out.extend(describe_types(sec["data"]))

    def filename(fileid):
        if fileid not in checksums:
            return "?file%d" % fileid
        stroff = checksums[fileid][0]
        name = strings[stroff:].split(b"\0")[0].decode("utf-8", "replace")
        return os.path.basename(name.replace("\\", "/")).lower()

    for fid, (_, ckind) in sorted(checksums.items()):
        out.append("cv file %s checksum=%d" % (filename(fid), ckind))
    for base, off, fid, line in sorted(set(lines)):
        out.append("cv line %s+0x%X %s:%d" % (base, off, filename(fid),
                                             line))
    return sorted(out)


def quote(args):
    return subprocess.list2cmdline(args)


def run(cmd, log):
    try:
        p = subprocess.run(cmd, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT)
        text = p.stdout.decode("utf-8", "replace")
        rc = p.returncode
    except OSError as e:
        text = str(e)
        rc = -1
    with open(log, "w", encoding="utf-8", newline="\n") as f:
        f.write(quote(cmd) + "\n\n" + text)
    return rc


def write_lines(path, lines):
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines) + "\n")


def find_ms_armasm(explicit):
    if explicit:
        return explicit
    if os.environ.get("ARMASM64"):
        return os.environ["ARMASM64"]
    found = shutil.which("armasm64")
    if found:
        return found
    pf86 = os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")
    vswhere = os.path.join(pf86, "Microsoft Visual Studio", "Installer",
                           "vswhere.exe")
    roots = []
    if os.path.exists(vswhere):
        p = subprocess.run([vswhere, "-all", "-products", "*", "-property",
                            "installationPath"], stdout=subprocess.PIPE)
        roots = p.stdout.decode("utf-8", "replace").split()
    hits = []
    for root in roots:
        hits += glob.glob(os.path.join(root, "VC", "Tools", "MSVC", "*",
                                       "bin", "Host*", "arm64",
                                       "armasm64.exe"))
    hits.sort()
    return hits[-1] if hits else None


def find_sdk_include(explicit):
    if explicit:
        return explicit
    pf86 = os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")
    hits = sorted(glob.glob(os.path.join(pf86, "Windows Kits", "10",
                                         "Include", "*", "*", "kxarm64.h")))
    return os.path.dirname(hits[-1]) if hits else None


def read_case(path):
    args, expect_fail, preprocess = [], False, False
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            s = line.strip()
            if not s:
                continue
            if not (s.startswith(";") or s.startswith("//")):
                break
            s = s.lstrip(";/").strip()
            if s.upper().startswith("ARGS:"):
                args.append(shlex.split(s[5:]))
            elif s.upper().replace(" ", "") == "EXPECT:FAIL":
                expect_fail = True
            elif s.upper() == "PREPROCESS":
                preprocess = True
    return args or [[]], expect_fail, preprocess


def preprocess(src, dst, args, opts, log):
    ec = any(a.upper() in ("ARM64EC", "-MACHINE:ARM64EC") for a in args)
    defines = ["-D_M_ARM64EC=1"] if ec else []
    if opts.cpp_kind == "cl":
        cmd = [opts.cpp, "/nologo", "/EP", "/I", opts.sdk_include] + defines
        cmd += ["/Tc", src]
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        with open(dst, "wb") as f:
            f.write(p.stdout)
        with open(log, "w", encoding="utf-8", newline="\n") as f:
            f.write(quote(cmd) + "\n\n" +
                    p.stderr.decode("utf-8", "replace"))
        return p.returncode
    cmd = [opts.cpp, "-E", "-P", "-x", "assembler-with-cpp",
           "-I", opts.sdk_include] + defines + [src, "-o", dst]
    return run(cmd, log)


def report_details(out, results):
    """Everything needed to review the run, as one text file.

    For each variant that did not pass it holds the logs and the diff; for
    every variant it holds the CodeView summary of Microsoft's object, so
    its S_COMPILE3 and line tables can be checked too.
    """
    lines = []

    def add(title, path, limit=400):
        if not os.path.exists(path):
            return
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read().splitlines()
        lines.append("")
        lines.append("== %s" % title)
        lines.extend(text[:limit])
        if len(text) > limit:
            lines.append("... %d more lines" % (len(text) - limit))

    for name, status, _ in results:
        stem, n = name.rsplit("#", 1)
        vdir = os.path.join(out, stem, n)
        if status != "PASS":
            for tag in ("preprocess", "llvm", "ms"):
                add("%s %s.log" % (name, tag),
                    os.path.join(vdir, tag + ".log"), 60)
            add("%s diff" % name, os.path.join(vdir, "diff.txt"))
        add("%s ms.cv.txt" % name, os.path.join(vdir, "ms.cv.txt"), 80)
    return lines


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--llvm", help="path to llvm-armasm64")
    ap.add_argument("--ms", help="path to Microsoft armasm64.exe")
    ap.add_argument("--cases", default=os.path.join(here, "cases"))
    ap.add_argument("--out", default=os.path.join(os.getcwd(),
                                                  "armasm64-compare-out"))
    ap.add_argument("--sdk-include", help="directory that holds kxarm64.h")
    ap.add_argument("--cpp", help="clang or cl.exe for PREPROCESS cases")
    ap.add_argument("--filter", help="run only cases whose name has this")
    ap.add_argument("--no-zip", action="store_true")
    opts = ap.parse_args()

    llvm = opts.llvm or shutil.which("llvm-armasm64")
    if not llvm or not os.path.exists(llvm):
        print("error: llvm-armasm64 not found; pass --llvm")
        return 2
    ms = find_ms_armasm(opts.ms)
    if ms and not os.path.exists(ms):
        print("error: %s does not exist" % ms)
        return 2
    opts.sdk_include = find_sdk_include(opts.sdk_include)
    if not opts.cpp:
        for name in ("clang", "clang-cl", "cl"):
            local = os.path.join(os.path.dirname(os.path.abspath(llvm)), name)
            for cand in (local, local + ".exe"):
                if os.path.exists(cand):
                    opts.cpp = cand
                    break
            opts.cpp = opts.cpp or shutil.which(name)
            if opts.cpp:
                break
    base = os.path.basename(opts.cpp or "").lower()
    opts.cpp_kind = "cl" if base in ("cl", "cl.exe", "clang-cl",
                                     "clang-cl.exe") else "clang"

    print("llvm-armasm64: %s" % llvm)
    print("armasm64:      %s" % (ms or "not found, running llvm-armasm64 "
                                      "only"))
    print("SDK headers:   %s" % (opts.sdk_include or "not found"))
    print("preprocessor:  %s" % (opts.cpp or "not found"))
    os.makedirs(opts.out, exist_ok=True)

    results = []
    cases = sorted(glob.glob(os.path.join(opts.cases, "*.asm")))
    for case in cases:
        stem = os.path.splitext(os.path.basename(case))[0]
        if opts.filter and opts.filter not in stem:
            continue
        variants, expect_fail, needs_cpp = read_case(case)
        for n, vargs in enumerate(variants, 1):
            name = "%s#%d" % (stem, n)
            vdir = os.path.join(opts.out, stem, str(n))
            os.makedirs(vdir, exist_ok=True)
            src = case
            if needs_cpp:
                if not opts.sdk_include or not opts.cpp:
                    results.append((name, "SKIP", "needs SDK headers and a "
                                    "preprocessor"))
                    continue
                src = os.path.join(vdir, stem + ".pp.asm")
                if preprocess(case, src, vargs, opts,
                              os.path.join(vdir, "preprocess.log")):
                    results.append((name, "FAIL", "preprocessing failed"))
                    continue
            tools = [("llvm", llvm)] + ([("ms", ms)] if ms else [])
            rcs = {}
            # Each assembler writes into its own directory under the same
            # file names, so the names recorded in the objects match.
            for tag, exe in tools:
                tdir = os.path.join(vdir, tag)
                os.makedirs(tdir, exist_ok=True)
                args = [a.replace("{dir}", os.path.dirname(case)).replace(
                    "{lst}", os.path.join(tdir, stem + ".lst"))
                    for a in vargs]
                obj = os.path.join(tdir, stem + ".obj")
                if os.path.exists(obj):
                    os.remove(obj)
                rcs[tag] = run([exe, "-nologo"] + args + [src, "-o", obj],
                               os.path.join(vdir, tag + ".log"))
            if expect_fail:
                bad = [t for t, rc in rcs.items() if rc == 0]
                results.append((name, "FAIL" if bad else "PASS",
                                ("accepted by " + ", ".join(bad)) if bad
                                else "rejected as expected"))
                continue
            bad = [t for t, rc in rcs.items() if rc != 0]
            if bad:
                results.append((name, "FAIL", "assembly failed: " +
                                ", ".join(bad)))
                continue
            norm = {}
            for tag, _ in tools:
                try:
                    c = Coff(os.path.join(vdir, tag, stem + ".obj"))
                    core, cv = normalize_core(c), normalize_cv(c)
                except (ValueError, struct.error) as e:
                    core, cv = ["unreadable: %s" % e], []
                write_lines(os.path.join(vdir, tag + ".norm.txt"), core)
                write_lines(os.path.join(vdir, tag + ".cv.txt"), cv)
                norm[tag] = (core, cv)
            if not ms:
                results.append((name, "SMOKE", "llvm-armasm64 only"))
                continue
            dcore = list(difflib.unified_diff(norm["ms"][0], norm["llvm"][0],
                                              "ms", "llvm", lineterm=""))
            dcv = list(difflib.unified_diff(norm["ms"][1], norm["llvm"][1],
                                            "ms", "llvm", lineterm=""))
            write_lines(os.path.join(vdir, "diff.txt"), dcore + [""] + dcv)
            if dcore:
                results.append((name, "FAIL", "objects differ, see %s" %
                                os.path.join(stem, str(n), "diff.txt")))
            elif dcv:
                results.append((name, "CVDIFF", "objects match, CodeView "
                                "differs, see %s" %
                                os.path.join(stem, str(n), "diff.txt")))
            else:
                results.append((name, "PASS", ""))

    summary = ["llvm-armasm64: %s" % llvm, "armasm64: %s" % ms, ""]
    for name, status, note in results:
        summary.append("%-6s %-28s %s" % (status, name, note))
    counts = {}
    for _, status, _ in results:
        counts[status] = counts.get(status, 0) + 1
    summary += ["", ", ".join("%s %d" % kv for kv in sorted(counts.items()))]
    write_lines(os.path.join(opts.out, "summary.txt"), summary)
    write_lines(os.path.join(opts.out, "report.txt"),
                summary + report_details(opts.out, results))
    print("\n".join(summary[2:]))
    print("\nReport to send back: %s" % os.path.join(opts.out, "report.txt"))
    if not opts.no_zip:
        z = shutil.make_archive(opts.out, "zip", opts.out)
        print("All results are in %s" % z)
    return 1 if counts.get("FAIL") else 0


if __name__ == "__main__":
    sys.exit(main())
