"""Standalone 0.5 replay: complete keys, atomic recovery, module validation."""
import os
from pathlib import Path
from subprocess import run
from tempfile import TemporaryDirectory

def test(root):
    src=root/"sample.mx"
    out=root/"obj.o"
    cache=root/"cache"
    src.write_bytes(Path("examples/arm64.mx").read_bytes())
    def call(kind, *flags, clean=False):
        args=["./mx",kind,src]
        if kind=="obj":
            args.extend([out,"--backend=mx","--target=arm64"])
        args.extend(flags)
        args.append("--no-cache" if clean else f"--cache={cache}")
        p=run(args,env={**os.environ,"MX_CLANG":"/bin/false"},capture_output=True,check=True)
        return out.read_bytes() if kind=="obj" else p.stdout

    baseline=call("obj",clean=True)
    assert call("obj")==baseline
    record,=cache.rglob("result-*")
    # A hit on the complete result needs no intermediate records.
    for f in record.parent.iterdir():
        if f!=record:
            f.unlink()
    out.write_bytes(b"corrupt")
    assert call("obj","--jobs=1")==baseline and list(record.parent.iterdir())==[record]
    record.write_bytes(b"damaged")
    assert call("obj")==baseline and record.stat().st_size>64
    for kind in ("obj","llvm"):
        for opts in [[],["--entry=ruta"],["--dotprod"],["--local"],["--raw"]]:
            expected=call(kind,*opts,clean=True)
            assert call(kind,*opts)==expected==call(kind,*opts)
    old=out.read_bytes()
    src.write_text(src.read_text()+"\nfn rota()->u64 { return ausente(); }\n")
    result=run(["./mx","obj",src,out,"--backend=mx","--target=arm64","--entry=ruta",
                f"--cache={cache}"],capture_output=True)
    assert result.returncode and out.read_bytes()==old and b"ausente" in result.stderr
    print("MX05_RESULTS_PASS complete=1 corruption=1 variants=10 error=1")


if __name__=="__main__":
    with TemporaryDirectory(prefix="mx05 results ") as d:
        test(Path(d))
