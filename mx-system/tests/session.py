"""Compare a live ARM64 session with isolated, uncached builds after each edit."""
from contextlib import contextmanager
import os
from pathlib import Path
from select import select
import subprocess
import tempfile

MX = Path(__file__).resolve().parents[1] / "mx"
ENV = {**os.environ, "MX_CLANG": "/bin/false"}
HEAD = "backend system;\n"
ROOT = "fn raiz(x:u64)->u64 { fill8(0,16,3); medio(x); return dot_i8(0,0,16); }"
MID = "fn medio(x:u64)->u64 { return hoja(x); }"
LEAF = "fn hoja(x:u64)->u64 { return x+1; }"
WRITE = LEAF.replace("return", "store8(0,x); return")
SIDE = "fn aparte(x:u64)->u64 { return x+7; }"
BASE = HEAD + "\n".join([ROOT, MID, LEAF, SIDE])
EDIT = BASE.replace(LEAF, WRITE)
MOVED = HEAD + "# }\r\n" + "\r\n".join([SIDE, WRITE, MID, ROOT])


@contextmanager
def session(folder, *opts):
    src, out, control = (folder / name for name in ("in.mx", "live.o", "clean.o"))
    src.write_text(BASE)
    out.unlink(missing_ok=True)
    with subprocess.Popen([MX, "session", src, out, *opts], env=ENV, text=True,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE) as proc:
        def build(text=None, *, bad=False, **expected):
            if text is not None:
                src.write_text(text)
            previous = out.read_bytes() if bad else None
            proc.stdin.write("build\n")
            proc.stdin.flush()
            if not select([proc.stdout], [], [], 15)[0]:
                raise TimeoutError("no reply to build")
            reply = proc.stdout.readline().strip().split()
            if bad:
                assert reply[:1] == ["ERROR"] and out.read_bytes() == previous, reply
                assert select([proc.stderr], [], [], 5)[0] and proc.stderr.readline().strip()
                return
            if reply[:1] != ["OK"] and select([proc.stderr], [], [], 0)[0]:
                raise AssertionError((reply, proc.stderr.readline()))
            assert reply[:1] == ["OK"], reply
            fields = dict(item.split("=", 1) for item in reply[1:])
            data = out.read_bytes()
            for key, value in dict(expected, bytes=len(data)).items():
                assert fields[key] == str(value), (key, value, reply)
            control.unlink(missing_ok=True)
            subprocess.run([MX, "obj", src, control, "--backend=mx", "--target=arm64",
                            "--no-cache", *opts], env=ENV, check=True, timeout=15)
            assert data == control.read_bytes() and data.startswith(b"\x7fELF"), reply
            return data

        try:
            yield src, out, build
            proc.stdin.write("quit\n")
            proc.stdin.flush()
            status = proc.wait(timeout=5)
            assert status == 0, proc.stderr.read()
        finally:
            if proc.poll() is None:
                proc.kill()


def test(folder):
    with session(folder, "--jobs=4") as (src, out, build):
        original = build(kind="cold", parsed=4, optimized=4, emitted=4, selected=4, written=1)
        build(kind="exact", parsed=0, optimized=0, emitted=0, written=0)
        out.unlink()
        build(kind="exact", emitted=0, written=1)
        replace_preserving_time(out, original[:-1] + bytes([original[-1] ^ 1]))
        build(kind="exact", emitted=0, written=1)
        # The changed leaf now writes to a region used by its grandparent.
        changed = build(EDIT, kind="edit", parsed=1, optimized=3)
        assert changed != original
        moved = build(MOVED, kind="edit", parsed=0, optimized=0, emitted=0)
        assert moved != changed
        replace_preserving_time(src, MOVED.replace("x+7", "x+9").encode())
        edited = build(kind="edit", parsed=1, optimized=1, emitted=1)
        assert edited != moved
        build(BASE[:-1], bad=True)
        build(BASE.replace(LEAF, LEAF.replace("x+1", "raiz(x)")), bad=True)
        restored = build(BASE)
        assert restored == original

    with session(folder, "--entry=aparte") as (_, _, build):
        single = build(kind="cold", selected=1)
        build(BASE.replace(LEAF, ""), bad=True)
        build(BASE.replace(LEAF, "fn hoja()->u64 { return 1; }"), bad=True)
        hidden = build(EDIT, selected=1, emitted=0)
        assert hidden == single
        # Previously inactive units become reachable, then disappear again.
        build(EDIT.replace("x+7", "raiz(x)"), selected=4)
        restored = build(BASE, selected=1)
        assert restored == single

    for opt in ("--dotprod", "--raw", "--local"):
        with session(folder, opt) as (_, _, build):
            build(kind="cold")
            build(EDIT, kind="edit")
            build(kind="exact", emitted=0)
    print("MX05_SESSION_PASS graph=ok order=ok validation=ok repair=ok variants=3")


def replace_preserving_time(path, content):
    st = path.stat()
    assert st.st_size == len(content)
    path.write_bytes(content)
    os.utime(path, ns=(st.st_atime_ns, st.st_mtime_ns))


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="mx05 session ") as tmp:
        test(Path(tmp))
