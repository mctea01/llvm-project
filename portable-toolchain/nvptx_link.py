"""Retry only LLVM libc bitcode links whose NVPTX wrapper lost its options."""
import os
import shlex
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path

ERROR = b"must pass in an explicit nvptx64 gpu architecture to 'nvlink'"
MAGIC = (b"BC\xc0\xde", b"\xde\xc0\x17\x0b")


def is_bc(path):
    with path.open("rb") as f:
        return f.read(4) in MAGIC


def inputs(args):
    files = []
    for arg in args:
        if arg.startswith("@"):
            raw = Path(arg[1:]).read_bytes()
            enc = "utf-16" if raw.startswith((b"\xff\xfe", b"\xfe\xff")) else "utf-8-sig"
            items = shlex.split(raw.decode(enc), posix=False)
            for item in items:
                item = item.strip('"')
                if item.startswith(("-", "@")) or not item.lower().endswith((".o", ".obj", ".bc")):
                    raise ValueError("Unexpected response file entry: " + item)
                files.append(Path(item).absolute())
        elif not arg.startswith("-") and arg.lower().endswith((".o", ".obj", ".bc")):
            files.append(Path(arg).absolute())
        else:
            raise ValueError("Unexpected link input: " + arg)
    if not files:
        raise ValueError("No object files found")
    for path in files:
        if not is_bc(path):
            raise ValueError("Expected LLVM bitcode: " + str(path))
    return files


def main(cmd):
    required = {"-r", "-nostdlib", "-flto", "-Wl,--lto-emit-llvm",
                "--target=nvptx64-nvidia-cuda", "-o"}
    if not required.issubset(cmd):
        return sp.call(cmd)
    outidx = cmd.index("-o") + 1
    out = Path(cmd[outidx]).absolute()
    if out.name not in ("libm.bc", "libc.bc"):
        return sp.call(cmd)
    result = sp.run(cmd, stderr=sp.PIPE)
    if not result.returncode or ERROR not in result.stderr:
        sys.stderr.buffer.write(result.stderr)
        if not result.returncode and not is_bc(out):
            raise ValueError("Invalid bitcode from clang: " + str(out))
        return result.returncode
    log = out.with_suffix(".nvptx.log")
    driver = Path(cmd[0]).absolute()
    with log.open("wb") as f:
        f.write(result.stderr)
        f.write(b"\nOriginal driver trace (-###):\n")
        f.flush()
        sp.run([str(driver), "-###", *cmd[1:]], stdout=f, stderr=f)
    print("NVPTX: retrying with short object paths. Log:", log, flush=True)
    indices = [i for i, a in enumerate(cmd) if i not in (0, outidx)
               and (a.startswith("@") or (not a.startswith("-") and
                    a.lower().endswith((".o", ".obj", ".bc"))))]
    files = inputs([cmd[i] for i in indices])
    # Keep all objects, their order and all driver options. No source files are changed.
    with tempfile.TemporaryDirectory(dir=out.parent, prefix="nvptx-") as tmp:
        work = Path(tmp)
        names = []
        for i, src in enumerate(files):
            name = f"{i:x}.o"
            try:
                os.link(src, work / name)
            except OSError:
                shutil.copyfile(src, work / name)
            names.append(name)
        retry = []
        for i, arg in enumerate(cmd):
            if i == 0:
                retry.append(str(driver))
            elif i == outidx:
                retry.append("result.bc")
            elif i == indices[0]:
                retry.extend(names)
            elif i not in indices:
                retry.append(arg)
        with log.open("ab") as f:
            f.write(f"\nShort driver trace ({len(files)} objects):\n".encode())
            f.flush()
            sp.run([*retry, "-###"], cwd=work, stdout=f, stderr=f)
            run = sp.run(retry, cwd=work, stderr=sp.PIPE)
            f.write(run.stderr)
        output = work / "result.bc"
        if run.returncode:
            sys.stderr.buffer.write(run.stderr)
            print("NVPTX: retry failed. See", log, file=sys.stderr)
            return run.returncode
        sys.stderr.buffer.write(run.stderr)
        if not is_bc(output):
            raise ValueError("Retry did not produce LLVM bitcode. See " + str(log))
        os.replace(output, out)
        print(f"NVPTX: linked {len(files)} inputs with the original Clang LTO options")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except (OSError, ValueError) as exc:
        sys.exit("NVPTX link: " + str(exc))
