// Compare identical MXIR instructions in dense memory and in a run map.
// Intentionally test unoptimized MXIR so no compiler rewrite hides a scan.
#include "parser.hpp"
#include "interpreter.hpp"
#include <algorithm>
#include <iostream>
#include <random>

namespace {
using mx::U;
using Bytes = std::vector<std::uint8_t>;
constexpr U seed = 368804096;
unsigned comparisons = 0;

void require(bool ok) {
    if (!ok) throw std::runtime_error("sparse mismatch after "+std::to_string(comparisons));
}

const mx::Program example = mx::parse(R"MX(
backend system;
fn fill(p:u64,n:u64,v:u64)->u64 { fill8(p,n,v); return size(); }
fn put(p:u64,x:u64)->u64 { store8(p,x); return load8(p); }
fn wide(p:u64,x:u64)->u64 { store64(p,x); return load64(p); }
fn half(p:u64,x:u64)->u64 { store16(p,x); return load16(p); }
fn word(p:u64,x:u64)->u64 { store32(p,x); return load32(p); }
fn move(p:u64,q:u64,n:u64)->u64 { copy(p,q,n); return 0; }
fn dot(p:u64,q:u64,n:u64)->u64 { return dot_i8(p,q,n); }
fn find(p:u64,n:u64,v:u64)->u64 { return find8(p,n,v); }
fn late(p:u64)->u64 { store8(0,7); store64(p,8); return 9; }
fn energy(p:u64)->u64 {
    fill8(0,size(),3);
    put(p,5);
    return dot_i8(0,0,size());
}
)MX");

void same(const Bytes& dense, const mx::SparseMemory& sparse) {
    std::size_t count=0;
    for (U i=0; i<dense.size(); ++i) {
        if (!i || dense[i]!=dense[i-1]) ++count;
        require(sparse.at(i)==dense[i]);
    }
    require(dense.size()==sparse.size() && count==sparse.runs());
}

struct Comparison {
    Bytes dense;
    mx::SparseMemory sparse;
    explicit Comparison(U size): dense(size,0), sparse(size) {}
    void call(const std::string& name, const std::vector<U>& args) {
        U e=0, f=0;
        U x=mx::interpret(example,name,args,dense,e);
        U y=mx::interpret_sparse(example,name,args,sparse,f);
        ++comparisons;
        require(x==y && e==f);
        same(dense,sparse);
    }
};

void differential() {
    std::mt19937_64 rng(seed);
    for (U n:{0,1,2,3,7,8,9,31,127}) {
        Comparison c(n);
        for (unsigned i=0; i<3000; ++i) {
            U a=rng()%(n+1), b=rng()%(n+1), v=rng();
            U len=rng()%(n-std::max(a,b)+1);
            if(i%13==0) len=n+1;
            if(i%19==0) a=~U(0);
            switch (rng()%9) {
                case 0: c.call("fill",{a,len,v}); break;
                case 1: c.call("move",{a,b,len}); break;
                case 2: c.call("find",{a,len,v}); break;
                case 3: c.call("dot",{a,b,len}); break;
                case 4: c.call("wide",{a,v}); break;
                case 5: c.call("half",{a,v}); break;
                case 6: c.call("word",{a,v}); break;
                case 7: c.call("late",{a}); break;
                default: c.call("put",{a,v}); break;
            }
        }
    }
    // All possible overlaps of two equally sized ranges on a small memory.
    for(U a=0;a<=9;a++) for(U b=0;b<=9;b++) for(U n=0;n<=9;n++) {
        Comparison c(8);
        c.call("wide",{0,0xf003008080ff0100ULL});
        c.call("move",{a,b,n});
        c.call("dot",{a,b,n});
    }
}

void limits() {
    mx::SparseMemory mem(16,3);
    U err=0;
    const auto call=[&](const std::string& op, std::vector<U> args, U fuel=100) {
        return mx::interpret_sparse(example,op,args,mem,err,fuel);
    };
    require(call("put",{5,7})==7 && err==0 && mem.runs()==3);
    Bytes expected(16,0);
    expected[5]=7;
    call("wide",{0,0xff80010203040506ULL});
    require(err==4); same(expected,mem);
    call("move",{9,5,1});
    require(err==4); same(expected,mem);
    call("move",{1,0,15},4);
    require(err==3); same(expected,mem);
    call("fill",{0,16,88},3);
    require(err==3); same(expected,mem);
    call("fill",{4,~U(0),9});
    require(err==1); same(expected,mem);
    call("put",{5,0});
    require(!err && mem.runs()==1);
    call("late",{15});
    require(err==1 && mem.at(0)==7 && mem.at(15)==0);
    bool threw=false;
    try { (void)mem.at(16); } catch(const std::out_of_range&) { threw=true; }
    require(threw);
}

void large() {
    for(U n:std::vector<U>{4096,U(1)<<36,~U(0)}) {
        mx::SparseMemory mem(n);
        const auto call=[&](const std::string& op, std::vector<U> args) {
            U err=0;
            U result=mx::interpret_sparse(example,op,args,mem,err,128);
            require(!err);
            return result;
        };
        const U value = call("energy",{n/2});
        require(value==9*n+16 && mem.runs()==3);
        if (n==(U(1)<<36))
            std::cout<<"MX_SPARSE_ENERGY logical_bytes="<<mem.size()
                     <<" energy="<<value<<" runs="<<mem.runs()<<'\n';
        require(call("find",{0,n,5})==n/2);
        require(call("find",{1,n-1,0})==n-1);
        require(call("fill",{0,n,128})==n && mem.runs()==1);
        require(call("dot",{0,0,n})==U(16384)*n);
        call("put",{n-1,127});
        require(call("dot",{0,1,n-1})==U(16384)*(n-2)-U(16256));
        call("move",{0,1,n-1});
        require(mem.at(n-2)==127 && mem.at(n-1)==127 && mem.runs()==2);
        call("move",{1,0,n-1});
        require(mem.at(n-2)==128 && mem.at(n-1)==127 && mem.runs()==2);
        call("fill",{n,0,8});
        require(!call("find",{n,0,7}) && !call("dot",{n,n,0}));
    }
}
} // namespace

int main() try {
    differential();
    limits();
    large();
    std::cout<<"MX_SPARSE_PASS seed="<<seed<<" dense_comparisons="<<comparisons
             <<" u64_max=ok\n";
} catch (const std::exception& e) {
    std::cerr<<"MX_SPARSE_FAIL "<<e.what()<<'\n';
    return 1;
}
