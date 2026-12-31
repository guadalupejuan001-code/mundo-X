"""Build independent Linux ELF objects, then combine them in source order."""
import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import platform
import secrets
import shlex
import shutil
import stat
import subprocess
import sys
import tempfile


SCHEMA = "native-v3"
OPTIONS = ["-x", "ir", "-O3", "-fPIC", "-Wno-override-module", "-c"]
MACHINES = {"aarch64": 183, "x86_64": 62}
MAX_OBJECT = 8 << 20


def digest(data):
    return hashlib.sha256(data).digest()


def check_object(data, machine):
    # The cache is a local, trusted build directory. Verify integrity and
    # ELF64, little-endian, relocatable object type before passing it to ld.
    return (len(data) >= 64 and data[:7] == b"\x7fELF\x02\x01\x01"
            and data[16:18] == b"\x01\x00" and int.from_bytes(data[18:20], "little") == machine)


def private_cache(root):
    root.mkdir(parents=True, exist_ok=True, mode=0o700)
    flags = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW
    parent = os.open(root, flags)
    try:
        info = os.fstat(parent)
        if info.st_uid != os.getuid() or info.st_mode & 0o002:
            raise ValueError("la caché debe ser propia y no escribible por terceros")
        try:
            os.mkdir(SCHEMA, 0o700, dir_fd=parent)
        except FileExistsError:
            pass
        fd = os.open(SCHEMA, flags, dir_fd=parent)
    finally:
        os.close(parent)
    info = os.fstat(fd)
    if info.st_uid != os.getuid() or info.st_mode & 0o077:
        os.close(fd)
        raise ValueError("la caché nativa debe ser privada")
    return fd


def read_cached(fd, key, machine):
    try:
        h = os.open(key.hex() + ".mxo", os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW, dir_fd=fd)
    except OSError:
        return None
    with os.fdopen(h, "rb") as file:
        st = os.fstat(file.fileno())
        if (not stat.S_ISREG(st.st_mode) or st.st_uid != os.getuid() or st.st_mode & 0o077
                or st.st_size > MAX_OBJECT + 32):
            return None
        raw = file.read(MAX_OBJECT + 33)
    data = raw[32:]
    if len(raw) == st.st_size and check_object(data, machine) and raw[:32] == digest(key + data):
        return data
    return None


def remember(fd, key, data):
    if len(data) > MAX_OBJECT:
        return
    temp = ".tmp-" + secrets.token_hex(16)
    h = os.open(temp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600, dir_fd=fd)
    try:
        with os.fdopen(h, "wb") as file:
            file.write(digest(key + data))
            file.write(data)
        os.replace(temp, key.hex() + ".mxo", src_dir_fd=fd, dst_dir_fd=fd)
    finally:
        try:
            os.unlink(temp, dir_fd=fd)
        except FileNotFoundError:
            pass


def compiler_id(cc, flags):
    # --version includes LLVM's default target. The executable hash also
    # distinguishes local drivers that don't implement --version.
    version = subprocess.run([cc, "--version"], capture_output=True)
    binary = hashlib.sha256()
    with open(cc, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            binary.update(block)
    cpu = []
    if any(f.endswith("=native") for f in flags):
        # Clang resolves -march=native / -mcpu=native into specific CPU and
        # feature flags. Ignore any temporary filenames in the driver plan.
        plan = subprocess.run([cc, *OPTIONS, *flags, "-", "-o", "/dev/null", "-###"],
                              capture_output=True, input=b"")
        if not plan.returncode:
            selectors = {"-target-cpu", "-tune-cpu", "-target-feature", "-target-abi", "-triple"}
            for line in (plan.stderr + plan.stdout).decode(errors="replace").splitlines():
                if "-cc1" in line:
                    opts = shlex.split(line)
                    cpu.extend((opt, opts[j+1]) for j, opt in enumerate(opts[:-1]) if opt in selectors)
        fields = {"vendor_id", "model name", "cpu family", "model", "stepping", "flags",
                  "Features", "CPU implementer", "CPU architecture", "CPU variant",
                  "CPU part", "CPU revision"}
        entries = Path("/proc/cpuinfo").read_text(errors="replace").splitlines()
        cpu += sorted(set(line for line in entries if line.partition(":")[0].strip() in fields))
    return json.dumps([SCHEMA, platform.machine(), cc, binary.hexdigest(), version.returncode,
                       digest(version.stdout).hex(), OPTIONS, flags, cpu]).encode()


def command(args):
    result = subprocess.run(args, capture_output=True)
    if result.returncode:
        reason = (result.stderr or result.stdout).decode(errors="replace").strip()
        raise RuntimeError(f"{args[0]} terminó con estado {result.returncode} {reason}")


def linker(target):
    if target == platform.machine():
        return "ld"
    for name in ("ld.lld", target + "-linux-gnu-ld", "ld.lld-18", "ld.lld-19"):
        path = shutil.which(name)
        if path:
            return path
    raise ValueError("para --split cruzado instala ld.lld o usa mx obj sin --split")


def assemble(args, flags, files, folder, cache):
    cc = shutil.which(os.environ.get("MX_CLANG", "clang"))
    if not cc:
        raise ValueError("no se encontró Clang, configura MX_CLANG")
    arch = platform.machine()
    for flag in flags:
        if flag in ("--target=aarch64-linux-gnu", "--target=x86_64-linux-gnu"):
            arch = flag.split("=")[1].split("-")[0]
        elif flag not in ("-mcpu=native", "-march=native", "-march=armv8.2-a+dotprod"):
            raise ValueError("opción no admitida " + flag)
    if arch not in MACHINES:
        raise ValueError("destino ELF no admitido " + arch)
    machine = MACHINES[arch]
    driver = compiler_id(cc, flags) if cache is not None else b""

    def compile_one(item):
        index, source = item
        ir = source.read_bytes()
        key = digest(driver + digest(ir))
        out = folder / f"{index:04d}.o"
        if cache is not None:
            saved = read_cached(cache, key, machine)
            if saved is not None:
                out.write_bytes(saved)
                return out, True
        # Give each function a stable filename even after source reordering.
        work = folder / str(index)
        work.mkdir()
        unit = work / "mx.ll"
        unit.write_bytes(ir)
        command([cc, *OPTIONS, *flags, unit, "-o", out])
        data = out.read_bytes()
        if not check_object(data, machine):
            raise ValueError(f"objeto ELF incorrecto para {source.name}")
        if cache is not None:
            remember(cache, key, data)
        return out, False

    jobs = min(len(files), args.jobs)
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        results = list(pool.map(compile_one, enumerate(files)))
    parts = [part for part, _ in results]
    if len(parts) > 1:
        final = folder / "module.o"
        command([linker(arch), "-r", "-o", final, *parts])
    else:
        final = parts[0]
    # A failed compile or link leaves any previous destination untouched.
    os.replace(final, args.output)
    if args.trace:
        hits = sum(hit for _, hit in results)
        print(f"MX_NATIVE compiled={len(parts)-hits} reused={hits} jobs={jobs}", file=sys.stderr)


def main(argv):
    parser = argparse.ArgumentParser(allow_abbrev=False)
    parser.add_argument("--input", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--cache", type=Path)
    parser.add_argument("--jobs", type=int, default=min(os.cpu_count() or 1, 4))
    parser.add_argument("--trace", action="store_true")
    end = argv.index("--") if "--" in argv else len(argv)
    args = parser.parse_args(argv[:end])
    files = sorted(args.input.glob("*.ll"))
    if not files or not 1 <= args.jobs <= 32:
        parser.error("se requieren módulos .ll y de 1 a 32 trabajadores")
    cache = private_cache(args.cache) if args.cache else None
    try:
        with tempfile.TemporaryDirectory(prefix=".mx-obj-", dir=args.output.absolute().parent) as tmp:
            assemble(args, argv[end + 1:], files, Path(tmp), cache)
    finally:
        if cache is not None:
            os.close(cache)


if __name__ == "__main__":
    try:
        main(sys.argv[1:])
    except (OSError, RuntimeError, ValueError) as error:
        sys.exit(f"MX_NATIVE {error}")
