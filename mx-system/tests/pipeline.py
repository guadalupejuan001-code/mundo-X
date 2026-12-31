"""Pruebas de extremo a extremo de lectura, optimización y emisión incrementales."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import re
import subprocess
import tempfile

MX = Path(__file__).resolve().parents[1] / "mx"
HEAD = "backend system;\n"
ROOT = "fn raiz(x:u64)->u64 { fill8(0,16,3); medio(x); return dot_i8(0,0,16); }"
MID = "fn medio(x:u64)->u64 { return hoja(x); }"
PURE = "fn hoja(x:u64)->u64 { return x+1; }"
WRITE = "fn hoja(x:u64)->u64 { store8(0,x); return x+1; }"
SIDE = "fn aislada(y:u64)->u64 { return (y << 8) + 7; }"
DOT = "fn pares(n:u64)->u64 { return dot_i8(0,0,n); }"
BASE = HEAD + "\n".join([ROOT, MID, PURE, SIDE, DOT])
EDIT = BASE.replace(PURE, WRITE)
MOVED = HEAD + "# } fn fantasma() {\r\n" + "\r\n".join([SIDE, DOT, WRITE, MID, ROOT])
FIELDS = {"parsed", "read_hits", "optimized", "opt_hits", "emitted", "emit_hits"}


def require(ok, *details):
    if not ok:
        raise AssertionError(details)


def invoke(path, args, cache=None, jobs=1, failure=False):
    options = ["--no-cache"] if cache is None else [f"--cache={cache}", "--trace"]
    cmd = [MX, args[0], path, *args[1:], f"--jobs={jobs}", *options]
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=20)
    if failure:
        require(p.returncode > 0 and not p.stdout, cmd, p.stderr, p.stdout[:200])
        return p.stderr, {}
    require(p.returncode == 0, cmd, p.returncode, p.stderr)
    stats = {}
    if cache is not None:
        lines = [s for s in p.stderr.splitlines() if s.startswith("MX_PIPE ")]
        require(len(lines) == 1, cmd, p.stderr)
        stats = {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", lines[0])}
        require(FIELDS <= stats.keys(), cmd, lines[0])
    return p.stdout, stats


def compare(path, cache, *args, **expected):
    result, stats = invoke(path, args, cache, 3)
    control, _ = invoke(path, args)
    require(result == control, args, "diferencia respecto de --jobs=1 --no-cache")
    for key, value in expected.items():
        require(stats[key] == value, args, expected, stats)
    return result, stats


def check(folder):
    src, cache = folder / "test.mx", folder / "cache"
    src.write_text(BASE)
    original, _ = compare(src, cache, "llvm", parsed=5, read_hits=0, optimized=5,
                          opt_hits=0, emitted=5, emit_hits=0)
    warm, _ = compare(src, cache, "llvm", parsed=0, read_hits=5, optimized=0,
                      opt_hits=5, emitted=0, emit_hits=5)
    require(warm == original, "resultado distinto en caliente")
    require(compare(src, cache, "run", "raiz", "5")[0] == "144\n", "fondo uniforme")

    # Solo cambia un cuerpo, pero ahora modifica la región que lee su abuelo.
    src.write_text(EDIT)
    changed, stats = compare(src, cache, "llvm", parsed=1, read_hits=4,
                             optimized=3, opt_hits=2)
    require(changed != original and stats["emitted"] >= 2 and stats["emit_hits"] >= 2,
            "invalidez transitiva o regeneración innecesaria", stats)
    for option in [[], ["--raw"], ["--local"], ["--sparse"]]:
        require(compare(src, cache, "run", "raiz", "5", *option)[0] == "160\n", option)
    for mode in ["ir", "llvm", "header", "plan", "check"]:
        compare(src, cache, mode)
    for option in ["--raw", "--local", "--dotprod"]:
        out, _ = compare(src, cache, "llvm", option)
        if option == "--dotprod":
            require("llvm.aarch64.neon.sdot" in out and "llvm.aarch64.neon.sdot" not in changed,
                    "mezcla de destinos")
    require(compare(src, cache, "llvm")[0] == changed, "mezcla de opciones")

    # El reordenamiento cambia líneas y orden de salida, no los cinco cuerpos.
    src.write_bytes(MOVED.encode())
    ir, _ = compare(src, cache, "ir", parsed=0, read_hits=5)
    require(re.search(r"\bret r\d+\s+# 7\b", ir), "línea real de raiz", ir)
    compare(src, cache, "plan")
    compare(src, cache, "llvm")
    for mode, prefix in [("ir", "fn "), ("llvm", "@mx_"), ("header", "mx_")]:
        out, _ = compare(src, cache, mode, "--entry=raiz", "--raw")
        for fn in ["hoja", "medio", "raiz", "aislada", "pares"]:
            require((prefix + fn in out) == (fn in ("hoja", "medio", "raiz")),
                    "cierre de dependencias", mode, fn)
    compare(src, cache, "plan", "--entry=aislada")
    only, _ = compare(src, cache, "llvm", "--entry=aislada")
    require("@mx_aislada(" in only and "@mx_raiz(" not in only, "selección")
    invoke(src, ["llvm", "--entry=fantasma"], cache, 3, failure=True)

    # Se valida incluso una llamada ajena a la entrada solicitada. El llamador
    # permanece en caché, ahora desplazado tanto en columna como en línea.
    prefix = HEAD + "// línea 2\r\n" + SIDE + "\n    "
    for leaf, word in [
        ("fn hoja()->u64 { return 4; }", "argumentos"),
        ("", "desconocida"),
    ]:
        src.write_bytes((prefix + MID + "\n" + leaf).encode())
        where = f"4:{5 + MID.index('hoja')}"
        for dest in (cache, None):
            error, _ = invoke(src, ["llvm", "--entry=aislada"], dest, 3, failure=True)
            require(re.search(where + r"\b", error) and word in error, where, word, error)
    src.write_text(BASE.replace(PURE, "fn hoja(x:u64)->u64 { return raiz(x); }"))
    error, _ = invoke(src, ["check"], cache, 3, failure=True)
    require("recursiva" in error, error)
    src.write_text(BASE)
    require(compare(src, cache, "llvm")[0] == original, "estado tras un error")

    # Solo se alteran entradas del directorio temporal privado de esta prueba.
    entries = [p for p in cache.rglob("*") if p.is_file() and not p.is_symlink()]
    require(entries, "no se encontró caché persistente")
    for entry in entries:
        with entry.open("r+b") as stream:
            stream.truncate(3)
    repaired, _ = compare(src, cache, "llvm", parsed=5, optimized=5, emitted=5)
    require(repaired == original, "emisión tras archivos truncados")
    compare(src, cache, "llvm", read_hits=5, opt_hits=5, emit_hits=5)


def concurrent(folder):
    # Distintos textos simultáneos comparten entradas y dejan una caché legible.
    cache = folder / "compartida"
    files = []
    for i in range(8):
        path = folder / f"p{i}.mx"
        path.write_text(EDIT if i % 2 else BASE)
        files.append(path)
    control = [invoke(p, ["llvm"])[0] for p in files[:2]]
    with ThreadPoolExecutor(max_workers=4) as pool:
        outputs = list(pool.map(lambda p: invoke(p, ["llvm"], cache, 3)[0], files))
    require(outputs == control * 4, "mezcla entre procesos")
    for path in files[:2]:
        compare(path, cache, "llvm")
        compare(path, cache, "llvm", parsed=0, optimized=0, emitted=0)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="mx03-") as tmp:
        check(Path(tmp))
        concurrent(Path(tmp))
    print("MX_PIPELINE_PASS functions=5 edit_parsed=1 edit_optimized=3 "
          "warm_parsed=0 warm_emitted=0 recovery=ok concurrent_builds=8")
