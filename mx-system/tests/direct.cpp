// Both objects have the same public C ABI and are compiled separately, without LTO.
#include "arm64.h"
#include "maquina.h"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

using U=std::uint64_t;
using B=std::uint8_t;
using Bytes=std::vector<B>;
extern "C" {
#define CONTROL(name) decltype(mx_##name) llvm_##name
CONTROL(desde16); CONTROL(desde32); CONTROL(desde64);
CONTROL(hacia16); CONTROL(hacia32); CONTROL(hacia64);
CONTROL(arit); CONTROL(fijo); CONTROL(salto); CONTROL(energia);
CONTROL(punto); CONTROL(buscar); CONTROL(mover); CONTROL(ruta);
CONTROL(suma_larga); CONTROL(cadena); CONTROL(demo); CONTROL(ejecutar);
#undef CONTROL
}
namespace {
constexpr U seed=403201;
const char* mode;
unsigned cases=0,range_errors=0,div_errors=0,movbe=0;
int signed_byte(int v){return v>=128?v-256:v;}
void require(bool ok,const std::string& msg){if(!ok)throw std::runtime_error(msg);}

// Both implementations have to match the oracle, including untouched areas
// and the memory that survives a trap. Offset the base by one byte.
template<class F,class... X>
void check(const char* name,F direct,F llvm,const Bytes& input,const Bytes& expected,
           U result,U trap,X... args){
    ++cases;
    range_errors+=trap==1;
    div_errors+=trap==2;
    for(auto fn:{direct,llvm}){
        Bytes data(input.size()+2,0xa5);
        std::copy(input.begin(),input.end(),data.begin()+1);
        U err=0;
        U got=fn(data.data()+1,input.size(),&err,U(args)...);
        if(got!=result || err!=trap || data.front()!=0xa5 || data.back()!=0xa5 ||
           !std::equal(expected.begin(),expected.end(),data.begin()+1)){
            std::fprintf(stderr,"MX04_FAIL mode=%s op=%s backend=%s case=%u value=%llu/%llu err=%llu/%llu\n",
                mode,name,fn==direct?"mx":"llvm",cases,(unsigned long long)got,
                (unsigned long long)result,(unsigned long long)err,(unsigned long long)trap);
            throw std::runtime_error("diferencia en valor, memoria o error");
        }
    }
}
#define CHECK(name,...) check(#name,mx_##name,llvm_##name,__VA_ARGS__)

template<class Load,class Store>
void words(unsigned width,Load a,Load b,Store c,Store d){
    std::mt19937_64 gen(seed+width);
    for(unsigned i=0;i<10000;i++){
        Bytes input(gen()%65);
        for(auto& x:input)x=B(gen());
        U n=input.size(),last=n>=width?n-width:0;
        const U positions[]={0,last,n,n+1,~U(0),U(0)-width,gen()%(n+1),last+1,1,3};
        U p=positions[i%10],val=gen(),loaded=0;
        bool fail=p>n || width>n-p;
        Bytes after=input;
        if(!fail)for(unsigned j=0;j<width;j++){
            loaded=(loaded<<8)|input[p+j];
            after[p+j]=B(val>>(8*(width-j-1)));
        }
        check("desde",a,b,input,input,loaded,fail,p);
        check("hacia",c,d,input,after,0,fail,p,val);
        movbe+=2;
    }
}

// Count down in the guest, using all six opcodes. The branch targets
// are bytes, so place a common loop at offset 2 and vary the entry point.
// One load followed by a decrement, a taken branch to 2 or a fallthrough
// to the same epilogue. The accumulator wraps modulo 256.
void install(Bytes& mem,U pc,B x){
    const Bytes program{1,x,2,255,5,2,3,24,4,24,0,0};
    std::copy(program.begin(),program.end(),mem.begin()+pc);
}

void regions_and_vm(){
    // Put a second hit at the end to distinguish earliest and latest matches.
    for(U i=0;i<=256;++i){
        Bytes b(260,9);
        b[0]=b[1+i]=b[257]=255;
        CHECK(buscar,b,b,i,0,1,257,511);
    }
    // Overlaps crossing a vector, cache-line or multi-block boundary, with
    // all 16 alignments for each copied length and both directions.
    Bytes block(700);
    std::mt19937_64 rng(seed+1);
    for(auto& v:block)v=B(rng());
    for(U n:{129,143,159,191,192,255,256,511})
        for(U i=0;i<16;i++)
            for(U delta:{1,7,15,16,31,32,63,64,127})
                for(bool back:{false,true}){
                    U dst=i+(back?delta:0),src=i+(back?0:delta);
                    Bytes expected=block;
                    std::memmove(expected.data()+dst,expected.data()+src,n);
                    CHECK(mover,block,expected,n,0,dst,src,n);
                }
    U sum=0;
    for(U n=0;n<=129;n++){
        if(n)sum+=U(signed_byte(block[n-1])*signed_byte(block[257+n-1]));
        CHECK(punto,block,block,sum,0,0,257,n);
    }
    // demo installs 10 bytes of code, then loads, adds, stores, reloads
    // and halts. A failed 16-bit store never writes half of its operand.
    auto demo=[](U n,U x){
        Bytes b(n,0xa5),expected=b;
        const Bytes code{1,B(x),2,1,3,24,4,24,0,0};
        const U installed=std::min<U>(10,n<2?n:n&~U(1));
        std::copy_n(code.begin(),installed,expected.begin());
        if(n>=25)expected[24]=B(x+1);
        CHECK(demo,b,expected,n<25?0:B(x+1),n<25, x);
    };
    for(U i=0;i<256;i++)demo(25,i);
    for(U n=0;n<25;n++)demo(n,0x12345678);
    for(unsigned x=0;x<=255;x++){
        Bytes program(1280,0xa5);
        U pc=256+16*(x&63);
        install(program,0,1);
        install(program,pc,B(x));
        auto expected=program;
        expected[24]=0;
        U steps=4+2*(x?x:256);
        CHECK(ejecutar,program,expected,0,0,pc,steps);
        CHECK(ejecutar,program,expected,257,0,pc,steps-1);
    }
}

void correctness(){
    words(2,mx_desde16,llvm_desde16,mx_hacia16,llvm_hacia16);
    words(4,mx_desde32,llvm_desde32,mx_hacia32,llvm_hacia32);
    words(8,mx_desde64,llvm_desde64,mx_hacia64,llvm_hacia64);
    std::mt19937_64 gen(seed);
    const Bytes empty;
    // Exact reference 7*3^n + 7*(3^n-1)/2 mod 2^64, n=10^9.
    CHECK(fijo,empty,empty,4525363033753621511ULL,0,7);
    CHECK(salto,empty,empty,7+3*~U(0),0,~U(0),7,1,3);
    for(unsigned t=0;t<2048;t++){
        U x=gen(),y=gen(),z=gen(),n=gen()%257;
        CHECK(arit,empty,empty,x*y+z,0,x,y,z);
        U affine=x;
        for(U j=0;j<n;j++)affine=affine*y+z;
        CHECK(salto,empty,empty,affine,0,n,x,y,z);
        U sum=0;
        for(unsigned j=0;j<16;j++)sum+=(x+j)*(j+1);
        CHECK(cadena,empty,empty,sum+x,0,x);
        CHECK(suma_larga,empty,empty,sum,0,x,x+1,x+2,x+3,x+4,x+5,x+6,x+7,
              x+8,x+9,x+10,x+11,x+12,x+13,x+14,x+15);
        Bytes b(256);
        for(auto& v:b)v=B(gen());
        auto p=gen()%51, q=gen()%51, i=gen()%260;
        auto valid=[&](U offset){return offset<=b.size() && n<=b.size()-offset;};
        bool bad=!valid(p) || !valid(q);
        U dot=0;
        if(!bad)for(U j=0;j<n;++j)dot+=U(signed_byte(b[p+j])*signed_byte(b[q+j]));
        CHECK(punto,b,b,dot,bad,p,q,n);
        Bytes out=b;
        if(!bad)std::memmove(out.data()+p,out.data()+q,n);
        CHECK(mover,b,out,bad?0:n,bad,p,q,n);
        U found=0;
        if(valid(p))while(found<n && b[p+found]!=B(y))++found;
        CHECK(buscar,b,b,found,!valid(p),p,n,y);
        out=b;
        bad=!valid(p) || p+i>=b.size();
        U energy=0;
        if(valid(p))std::fill_n(out.begin()+p,n,B(y));
        if(!bad){
            out[p+i]=B(x);
            for(U j=0;j<n;++j){int a=signed_byte(out[p+j]);energy+=U(a*a);}
        }
        CHECK(energia,b,out,energy,bad,p,n,y,i,x);
        p=t%13==0?~U(0):gen()%260;
        n=t%5==0?0:n;
        out=b;
        out[0]=B(x);
        U trap=p>b.size()-4?1:(n==0?2:0), value=0;
        if(!trap){
            U w=0;
            for(unsigned j=0;j<4;j++)w|=U(out[p+j])<<(8*j);
            U u=w/n+out[p+1]%n;
            value=x+u;
            out[1]=B(u);
        }
        CHECK(ruta,b,out,value,trap,p,n,x);
    }
    // Exercise every possible tail and overflow of a single 32-bit sum.
    for(U n:{0,1,15,16,17,63,64,65,65535,65536,65537,131073,1048577}){
        Bytes b(2*n+1,128);
        CHECK(punto,b,b,16384*n,0,0,n+1,n);
        std::fill(b.begin()+n+1,b.end(),127);
        CHECK(punto,b,b,U(0)-16256*n,0,0,n+1,n);
    }
    CHECK(mover,empty,empty,0,0,0,0,0);
    CHECK(buscar,empty,empty,0,0,0,0,123);
    CHECK(punto,empty,empty,0,0,0,0,0);
    Bytes tail(8,27);
    CHECK(punto,tail,tail,0,1,0,0,~U(0));
    CHECK(mover,tail,tail,0,1,0,~U(0),2);
    CHECK(buscar,tail,tail,0,1,~U(0),1,5);
    regions_and_vm();
    std::printf("MX04_PASS mode=%s seed=%llu pairs=%u movbe=%u range=%u divzero=%u max_dot=1048577 mini_vm=281 vm_loop=512 find_positions=257 overlap=2304 mixed_dot=130\n",
                mode,(unsigned long long)seed,cases,movbe,range_errors,div_errors);
}

volatile U sink;
struct Sample{double ns;U sum;};

// Both backends pass through the same loop and indirect call site.
template<class F,class Op> __attribute__((noinline))
Sample timed(F fn,Op op,Bytes& data,U count){
    U err=0,sum=0;
    auto begin=std::chrono::steady_clock::now();
    for(U j=0;j<count;j++)sum+=op(fn,data.data(),data.size(),&err,j);
    auto end=std::chrono::steady_clock::now();
    sink=sum;
    require(!err,"unexpected trap in benchmark");
    return {std::chrono::duration<double,std::nano>(end-begin).count()/double(count),sum};
}

double median(std::vector<double> data){
    std::sort(data.begin(),data.end());
    auto i=data.size()/2;
    return (data[i-1]+data[i])/2;
}

template<class F,class Op>
void bench(const char* name,F direct,F llvm,Op op,U n,const Bytes& input){
    constexpr int rounds=20;
    Bytes work=input,expected=input;
    std::vector<double> mx_ns,llvm_ns;
    unsigned wins=0;
    for(int r=-2;r<rounds;r++){
        bool mx_first=(r%2==0);
        std::copy(input.begin(),input.end(),work.begin());
        auto a=timed(mx_first?direct:llvm,op,work,n);
        expected=work;
        std::copy(input.begin(),input.end(),work.begin());
        auto b=timed(mx_first?llvm:direct,op,work,n);
        require(a.sum==b.sum && expected==work,std::string(name)+" different output");
        if(r<0)continue;
        if(!mx_first)std::swap(a,b);
        mx_ns.push_back(a.ns);
        llvm_ns.push_back(b.ns);
        wins+=a.ns<b.ns;
    }
    std::printf("MX04_SAMPLES mode=%s op=%s mx/llvm",mode,name);
    for(int r=0;r<rounds;r++)std::printf(" %.4f/%.4f",mx_ns[r],llvm_ns[r]);
    const auto x=median(mx_ns),y=median(llvm_ns);
    std::printf("\nMX04_BENCH mode=%s op=%s mx_ns=%.5f llvm_ns=%.5f llvm_over_mx=%.4f wins=%u rounds=%d n=%llu\n",
                mode,name,x,y,y/x,wins,rounds,(unsigned long long)n);
}

void performance(){
    Bytes data(32768);
    std::mt19937_64 gen(seed);
    for(auto& x:data)x=B(gen()%255);
    auto get=[](auto f,B* p,U n,U* e,U i){return f(p,n,e,i&63);};
    auto put=[](auto f,B* p,U n,U* e,U i){return f(p,n,e,i&63,i*7919);};
#define RUN(label,fn,op,n) bench(label,mx_##fn,llvm_##fn,op,n,data)
    RUN("load16",desde16,get,1000000);
    RUN("load32",desde32,get,1000000);
    RUN("load64",desde64,get,1000000);
    RUN("store16",hacia16,put,1000000);
    RUN("store32",hacia32,put,1000000);
    RUN("store64",hacia64,put,1000000);
    RUN("mul_add",arit,[](auto f,B* p,U n,U* e,U i){return f(p,n,e,i,3,7);},1000000);
    RUN("fixed_1G",fijo,[](auto f,B* p,U n,U* e,U i){return f(p,n,e,i);},1000000);
    RUN("affine_1M",salto,[](auto f,B* p,U n,U* e,U i){return f(p,n,e,1000000,i,3,7);},100000);
    RUN("fill_delta_4096",energia,[](auto f,B* p,U n,U* e,U i){return f(p,n,e,0,4096,3,i&4095,i+5);},4096);
    RUN("dot_8192",punto,[](auto f,B* p,U n,U* e,U i){return f(p,n,e,i&31,16384,8192);},2048);
    RUN("dot_8195",punto,[](auto f,B* p,U n,U* e,U i){return f(p,n,e,i&31,16384,8195);},2048);
    RUN("find_miss_4096",buscar,[](auto f,B* p,U n,U* e,U i){return f(p,n,e,i&31,4096,255);},4096);
    RUN("copy_4096",mover,[](auto f,B* p,U n,U* e,U i){return f(p,n,e,16384,i&31,4096);},4096);
    RUN("call",ruta,[](auto f,B* p,U n,U* e,U i){return f(p,n,e,4+(i&31),7,i);},500000);
    RUN("mini_vm",demo,[](auto f,B* p,U n,U* e,U i){return f(p,n,e,i);},200000);
    // 64 input streams. With x in [128,191] there are 260..386 guest
    // instructions per invocation (mean 323), including the halt itself.
    // The compiler cannot see the bytecode when lowering ejecutar().
    install(data,0,1);
    for(U k=0;k<64;k++)install(data,256+16*k,B(128+k));
    RUN("vm_loop",ejecutar,[](auto f,B* p,U n,U* e,U i){return f(p,n,e,256+16*(i&63),516);},2048);
#undef RUN
}
} // namespace

int main(int argc,char** argv)try{
    mode=argc>=2?argv[1]:"unknown";
    correctness();
    if(argc==3 && std::string(argv[2])=="bench")performance();
    return 0;
}catch(const std::exception& e){
    std::fprintf(stderr,"MX04_FAIL %s\n",e.what());
    return 1;
}
