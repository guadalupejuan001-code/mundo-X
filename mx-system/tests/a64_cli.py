"""Check the direct backend, isolation, caching and executable ARM64 edges."""
import os
from pathlib import Path
import platform
import subprocess
import tempfile

def run(*args,ok=True):
    p=subprocess.run(args,env={**os.environ,"MX_CLANG":"/bin/false"},
                     capture_output=True,text=True,timeout=60)
    if (p.returncode==0)!=ok:
        raise AssertionError((args,p.returncode,p.stderr[:900]))
    return p

def test(d):
    cache=d/"objects"
    obj=d/"out.o"
    dest="--target=arm64"
    def emit(src,*args,ok=True):
        return run("./mx","obj",src,obj,"--backend=mx",dest,"--trace",
                   f"--cache={cache}",*args,ok=ok).stderr
    src=Path("examples/arm64.mx")
    assert "movbe=6" in emit(src,"--jobs=4")
    data=obj.read_bytes()
    assert data[:6]==b"\x7fELF\x02\x01" and data[18:20]==b"\xb7\0"
    assert "compiled=0" in emit(src,"--jobs=1") and data==obj.read_bytes()
    assert "compiled=0" not in emit(src,"--dotprod") and data!=obj.read_bytes()
    assert "compiled=0" in emit(src) and data==obj.read_bytes()
    entry=next(cache.rglob("arm64-base-*"))
    entry.write_bytes(b"broken")
    assert "compiled=1 " in emit(src) and data==obj.read_bytes()
    emit(src,"--jobs=2","--no-cache")
    assert data==obj.read_bytes()
    for bad in ("--native","--whole","--split","--target=x86_64","--entry=missing"):
        emit(src,bad,ok=False)
        assert obj.read_bytes()==data
    assert "compiled=0 reused=2 " in emit(src,"--entry=ruta")
    symbols=run("readelf","-Ws",obj).stdout
    assert "mx_ruta" in symbols and "mx_parte" in symbols and "mx_punto" not in symbols
    assert "R_AARCH64_CALL26" in run("readelf","-rW",obj).stdout
    for s in list(Path("examples").glob("*.mx"))+[Path("tests/arith.mx")]:
        for mode in ("--local","--raw","--dotprod"):
            emit(s,mode)
    # Exercise a first-instruction loop and a frame exceeding 4 KiB. The
    # separate native harness covers calls with 16 u64 arguments.
    src=d/"edge.mx"
    src.write_text("backend system; fn primera(p:u64)->u64{"
        "while load8(p)<5{store8(p,load8(p)+1);}return 77;}\n"
        "fn eco("+",".join(f"a{i}:u64" for i in range(16))+")->u64{return a0;}\n"
        "fn grande(x:u64)->u64{"+
        "".join(f"let v{i}=x;" for i in range(510))+
        "return eco("+"+".join(f"v{i}" for i in range(510))+",x"*15+");}\n")
    # The raw MXIR keeps the independent locals alive to force stack spills.
    emit(src,"--raw")
    if platform.machine()=="aarch64":
        check=d/"edge.cpp"
        check.write_text("""
#include <cstdint>
using U=std::uint64_t;
extern "C" U mx_primera(unsigned char*,U,U*,U);
extern "C" U mx_grande(unsigned char*,U,U*,U);
int main(){
  unsigned char mem[16]={}; U err=0;
  if(mx_primera(mem,16,&err,3)!=77 || err || mem[3]!=5)return 1;
  for(int i=0;i<16;++i)if(i!=3 && mem[i])return 2;
  for(U x=0;x<1000;++x)if(mx_grande(mem,16,&err,x)!=510*x || err)return 3;
}
""")
        run(os.environ.get("CXX","g++"),check,obj,"-o",d/"edge")
        run(d/"edge")
    print("MX04_CROSS_PASS cache=ok isolated=1 deterministic=1 backend=mx host="+platform.machine())

if __name__=="__main__":
    with tempfile.TemporaryDirectory(prefix="mx04-") as d:
        test(Path(d))
