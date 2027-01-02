// Ambas ejecuciones del intérprete ven exactamente los mismos argumentos y bytes.
// El oráculo adicional usa la memoria final cuando la última instrucción
// consultó esa misma región sin escrituras posteriores.
#include "optimizer.hpp"
#include "interpreter.hpp"
#include "parser.hpp"
#include <cstdint>
#include <iostream>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using mx::U;
using Bytes = std::vector<std::uint8_t>;
constexpr U seed = 310126203;
std::mt19937_64 rng(seed);
std::size_t programs=0, cases=0, traps=0, checked=0;
const std::string query = "(dot_i8(p,p,n) | (find8(p,n,t)<<32))";
const std::string start =
    "backend system; fn run(p:u64,n:u64,a:u64,b:u64,x:u64,y:u64,t:u64,c:u64)->u64 { ";
const std::string helpers =
    "fn pure(x:u64)->u64 { return x+1; }"
    "fn read(a:u64)->u64 { return load8(a); }"
    "fn write(a:u64,x:u64)->u64 { store8(a,x); return x; }"
    "fn via(a:u64,x:u64)->u64 { return write(a,x); }";

// Exercise the effect summary alone. The reader separately rejects cycles
// and missing symbols. The analysis must terminate even on incomplete IR.
void write_summary() {
    mx::Program p;
    auto add=[&](std::string name,std::vector<std::string> callees,std::string op=""){
        mx::Function f{name,0,0,{}};
        for(auto& c:callees)f.code.push_back({"call",-1,{},0,c,1});
        if(!op.empty())f.code.push_back({op,-1,{},0,"",1});
        p.funcs.push_back(std::move(f));
    };
    add("root",{"left","right","left"});
    add("left",{"relay"});
    add("right",{"relay"});
    add("relay",{"sink"});
    add("sink",{"relay"},"store8");
    add("pure_a",{"pure_b"},"load8");
    add("pure_b",{"pure_a"});
    add("outside",{"unknown"});
    add("unknown",{"missing"});
    add("copy_op",{},"copy");
    add("fill_op",{},"fill8");
    const std::set<std::string> expected{"root","left","right","relay","sink",
                                         "outside","unknown","copy_op","fill_op"};
    const mx::state::Calls direct(p);
    std::vector<const mx::Function*> view;
    for(auto it=p.funcs.rbegin();it!=p.funcs.rend();++it)view.push_back(&*it);
    const mx::state::Calls reverse(view);
    if(direct.dirty!=expected || reverse.dirty!=expected || !reverse.changes("missing") ||
       reverse.changes("pure_a") || reverse.changes("pure_b"))
        throw std::runtime_error("incorrect transitive write summary");
}

struct Path {
    std::string source;
    mx::Program original, optimized;
    bool oracle;
    explicit Path(const std::string& body, const std::string& result=query)
        : source(start+body+" return "+result+"; } "+helpers),
          original(mx::parse(source)), optimized(original), oracle(result==query) {
        mx::optimize(optimized);
        ++programs;
    }
    void run(const Bytes& mem, U p, U n, U a, U b, U x, U y, U t, U c) const {
        const std::vector<U> args{p,n,a,b,x,y,t,c};
        Bytes left=mem, right=mem;
        U e=0, f=0;
        ++cases;
        auto v=mx::interpret(original,"run",args,left,e,1000000);
        auto w=mx::interpret(optimized,"run",args,right,f,1000000);
        if(e) ++traps;
        auto fail=[&](const char* reason) {
            std::cerr << reason << " case=" << cases << " program=" << source << "\nargs:";
            for(U q:args) std::cerr << ' ' << q;
            std::cerr << "\nmem:";
            for(auto q:mem) std::cerr << ' ' << unsigned(q);
            std::cerr << "\nvalue=" << v << '/' << w << " error=" << e << '/' << f << '\n';
            throw std::runtime_error("state mismatch");
        };
        if(e==3 || f==3) fail("budget");
        if(v!=w || e!=f || left!=right) fail("differential");
        if(!e && oracle) {
            if(p>left.size() || n>left.size()-p) fail("range");
            U first=n, sum=0;
            for(U j=0;j<n;++j) {
                int z=left[p+j];
                if(first==n && z==int(t&255)) first=j;
                if(z>=128) z-=256;
                sum+=U(z*z);
            }
            if(sum>0xffffffffULL || v!=(sum | (first<<32))) fail("oracle");
            ++checked;
        }
    }
};

void overlap() {
    Bytes m{0x81,17,35,255,0,127,0,5,6,246,80,90,130,17,0,0,7,9,8,12};
    for(auto i:{"8","16","32","64"}) for(auto j:{"8","16","32","64"}) {
        // Segundo acceso igual, parcialmente solapado, exterior o inválido.
        Path test(std::string("fill8(p,n,x);store")+i+"(a,y);store"+j+"(b,c);");
        for(U a=0;a<=m.size();a++) for(U b=0;b<=m.size();b++) {
            U x=rng(), y=rng(), c=rng();
            for(U needle:{x,y,c,U(0)}) test.run(m,4,11,a,b,x,y,needle,c);
        }
    }
}

void exercise(const Path& test) {
    for(U j=0;j<640;++j) {
        Bytes m(j%29==0 ? 0 : (j%3 ? 56 : rng()%192));
        for(auto& q:m) q=std::uint8_t(rng());
        U p=m.empty()?0:rng()%(m.size()/2+1);
        U n=(j%4==0)?m.size()-p:rng()%(m.size()-p+1);
        U a=p+(n?rng()%n:0), b=p+(n?rng()%n:0);
        switch(j%20){
            case 0: p=0; n=0; break;
            case 1: p=m.size(); n=0; break;
            case 2: a=b; break;
            case 3: a=p; b=p+n; break;
            case 4: a=p-1; b=p+1; break;
            case 5: a=~U(0); break;
            case 6: b=~U(0)-3; break;
            case 7: p=~U(0)-2; n=8; break;
            case 8: n=~U(0); break;
            case 9: a=p; b=p; break;
            case 10: a=b=m.size(); break;
            case 11: a=p; b=p+1; break;
            case 12: a=p+n-1; b=p; break;
        }
        const U edge[]={0,1,127,128,255,256,0x8080,~U(0),rng()};
        U x=edge[rng()%9], y=edge[rng()%9], c=rng();
        U t=j%3==0?x:j%3==1?y:rng();
        test.run(m,p,n,a,b,x,y,t,c);
    }
}

void branches() {
    // Si el desplazamiento 64 se confunde con 0 en la máscara de posiciones,
    // el primer byte del fondo se pierde pese a permanecer intacto.
    Path("fill8(p,n,x); store8(p+64,c); store8(p+65,c);")
        .run(Bytes(70),2,68,0,0,255,0,255,1);
    Path("fill8(p,n,x); store64(p,c); store64(p+8,c);")
        .run(Bytes(17),0,17,0,0,128,0,128,1);
    for(const char* body : {
        "if c&1 { fill8(p,n,x); }",
        "if c&1 { fill8(p,n,x); } else { fill8(p,n,y); }",
        "if c&1 { fill8(p,n,x); store8(a,y); } else { fill8(p,n,x); store8(b,t); }",
        "if c&1 { fill8(a,n,x); } else { fill8(b,n,x); }",
        "fill8(p,n,x); if c&1 { store8(a,y); }",
        "fill8(p,n,x); if c&1 { store16(a,y); } else { store32(b,x); } store8(a,t);",
        "fill8(p,n,x); if c&1 { if c&2 {store8(a,c);} } else {store8(b,t);}",
        "fill8(p,n,x); store8(a,y); if c&1 {store8(a,x);} else {store8(b,t);}",
        "fill8(p,n,x); store8(a,y); fill8(p,n,t); store8(b,c);",
        "fill8(p,n,x); store8(a,y); fill8(a,c&7,t);",
        "fill8(p,n,x); var d=a; store8(d,y); d=b; store8(d,c);",
        "fill8(p,n,x); var v=x; if c&2 {v=y;} store8(a,v); v=t; store8(b,v);",
        "var v=x; fill8(p,n,v); v=y; store8(a,v);",
        "var addr=p; if c&1 {addr=a;} fill8(addr,n,x); store32(b,y);",
        "var len=n; if c&1 {len=c&15;} fill8(p,len,x); store8(a,y);",
        "fill8(p,n,x); pure(t); store8(a,pure(y)); read(b);",
        "fill8(p,n,x); write(a,y); write(b,t);",
        "fill8(p,n,x); if c&2 {via(a,y);} else {read(b);}",
        "fill8(p,n,x); store8(a,y); copy(b,a,c&15);",
        "fill8(p,n,x); if c&1 {copy(a,b,3);} else {copy(b,a,2);}",
        "fill8(p,n,x); store8(a,y); let z=10/(c&1); store8(b,z);",
        "fill8(p,n,x); store64(p,c); store64(p+8,c);",
        "fill8(p,n,x); store64(p,c); store64(p+8,c); store8(p+16,y);",
        "fill8(p,n,x); store8(p+64,c); store8(p+65,c);",
        "fill8(p,n,x); var i=0; while i<(c&7) { store8(a+i,y+i); i=i+1; }",
        "fill8(p,n,x); var i=0; while i<(c&7) { store16(a+(i&1),y+i); i=i+1; }",
        "var i=0; while i<(c&7) { fill8(p,n,x+i); store8(a+i,y); i=i+1; }",
        "fill8(p,n,x); var i=0; while i<(c&7) { if i&1 {via(a+i,y);} else {store8(b,i);} i=i+1; }"
    }) exercise(Path(body));
    exercise(Path("fill8(p,n,x); var z=0; var i=0; while i<(c&7) {"
                  "store8(a+i,y+i); z=z+"+query+"; i=i+1; }", "z ^ "+query));
    exercise(Path("fill8(p,n,x); store8(a,y); let first="+query+"; store8(b,x);", "first ^ "+query));
    exercise(Path("fill8(p,n,x); store8(a,y); let first="+query+"; if c&1 {fill8(p,n,t);} "
                  "store16(b,c);", "first ^ "+query));
    exercise(Path("fill8(p,n,x); store8(a,y); let first="+query+"; fill8(a,c&7,t); store8(b,x);",
                  "first ^ dot_i8(a,a,c&7) ^ find8(a,c&7,t)"));
    exercise(Path("fill8(p,n,x); var i=0; var z=0; while i<(c&7) {"
                  "if i&1 {fill8(p,n,i);} store8(b+i,y); z=z+"+query+"; i=i+1; }", "z ^ "+query));
    exercise(Path("fill8(p,n,x); if c&1 {store8(a,y); return find8(p,n,t);}", "dot_i8(p,p,n)"));
    exercise(Path("fill8(p,n,x); store8(a,y);", "dot_i8(p,b,n)"));
    exercise(Path("fill8(p,n,x); store8(a,y);", "dot_i8(p,p,n+1)"));
    exercise(Path("fill8(p,n,x); store8(a,y);", "find8(p+1,n,t)"));
    exercise(Path("fill8(p,n,x); store8(a,y);", "find8(p,n,via(b,t))"));
    exercise(Path("fill8(p,n,x); if c&1 { store8(a,y); }", "dot_i8(p,p,n)"));
    exercise(Path("fill8(p,n,x); if c&1 { store8(a,y); }", "find8(p,n,t)"));
}
} // namespace

int main() try {
    write_summary();
    // Even when the unmodified tail is long, the rewrite is all or nothing.
    std::string src="backend system; fn f(p:u64,n:u64,x:u64,y:u64)->u64 {";
    for(int i=0;i<70;i++)src+="fill8(p,n,x);store8(p,y);find8(p,n,x);";
    for(int i=0;i<3400;i++)src+="store8(p,y);";
    auto capped=mx::parse(src+"return y;}");
    auto stats=mx::optimize(capped);
    if(stats.graph.budget!=1 || capped.funcs.front().code.size()>4096 || stats.graph.searches)
        throw std::runtime_error("partial graph on resource limit");
    overlap();
    branches();
    std::cout<<"MX_PATHS_PASS seed="<<seed<<" programs="<<programs<<" differential="<<cases
             <<" independent_queries="<<checked<<" expected_traps="<<traps<<'\n';
} catch(const std::exception& e) {
    std::cerr<<"MX_PATHS_FAIL seed="<<seed<<" reason="<<e.what()<<'\n';
    return 1;
}
