#include "laplace.h"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

using U = std::uint64_t;
using Memory = std::vector<std::uint8_t>;
extern "C" {
    decltype(mx_ejemplo) base_ejemplo;
    decltype(mx_energia_delta) base_energia_delta;
    decltype(mx_excepciones) base_excepciones;
    decltype(mx_bifurca) base_bifurca;
    decltype(mx_iteradas) base_iteradas;
    decltype(mx_salto) base_salto;
    decltype(mx_observable) base_observable;
}
static unsigned checks, traps;
static void require(bool ok) {
    if(!ok) throw std::runtime_error("native state mismatch at case "+std::to_string(checks));
}

template<class F, class... T>
static U compare(const Memory& bytes,F local,F global,T... args) {
    ++checks;
    Memory a=bytes,b=bytes;
    U e=0,f=0;
    U x=local(a.data(),a.size(),&e,args...);
    U y=global(b.data(),b.size(),&f,args...);
    require(x==y && e==f && a==b);
    if(e) ++traps;
    return y;
}

static void correctness(){
    std::mt19937_64 rnd(36880);
    Memory bytes(4096,73);
    require(compare(bytes,base_ejemplo,mx_ejemplo)==36880);
    bytes.resize(256);
    for(int t=0;t<5000;t++){
        for(auto& b:bytes)b=std::uint8_t(rnd());
        U p=rnd()%23, n=rnd()%257, i=rnd()%270, j=rnd()%260;
        if(t%5==0)j=i;
        if(t%7==0)i=0;
        if(t%31==0)i=~U(0);
        if(t%41==0)n=0;
        U x=rnd(),b=t%3==0?3:t%3==1?5:rnd(),m=rnd(),s=rnd();
        compare(bytes,base_energia_delta,mx_energia_delta,p,n,b,i,x);
        compare(bytes,base_excepciones,mx_excepciones,p,n,i,j,x,b);
        compare(bytes,base_bifurca,mx_bifurca,p,n,i,x,b&1);
        compare(bytes,base_iteradas,mx_iteradas,p,n,rnd()%70);
        compare(bytes,base_observable,mx_observable,n+5,s);
        U want=s;
        for(U z=0;z<n;z++)want=want*m+x;
        require(compare(bytes,base_salto,mx_salto,n,s,m,x)==want);
    }
    U e=0;
    require(mx_salto(bytes.data(),bytes.size(),&e,U(1)<<50,7,1,3)==(U(3)<<50)+7 && e==0);
    // Independent geometric series for x=3*x+7, seed 7, arithmetic mod 2^64.
    // Python: (7*pow(3,10**9,2**64)+7*((pow(3,10**9,2**65)-1)//2)) % 2**64
    require(mx_fijo(bytes.data(),bytes.size(),&e,7)==4525363033753621511ULL && e==0);
    std::printf("STATE_NATIVE_PASS cases=%u traps=%u example=36880 fixed=4525363033753621511\n",checks,traps);
}

static volatile U sink;
template<class F>
static double timed(F f,int count) {
    U sum=0;
    auto t=std::chrono::steady_clock::now();
    for(int i=0;i<count;++i)sum+=f(U(i));
    auto end=std::chrono::steady_clock::now();
    sink=sum;
    return std::chrono::duration<double,std::nano>(end-t).count()/count;
}
template<class A,class B>
static void bench(const char* name,A a,B b,int na,int nb){
    for(U j=0;j<4;j++)require(a(j)==b(j));
    std::vector<double> x,y;
    for(int j=0;j<13;j++){
        if(j%2==0)x.push_back(timed(a,na));
        y.push_back(timed(b,nb));
        if(j%2!=0)x.push_back(timed(a,na));
    }
    std::printf("STATE_SAMPLES %s",name);
    for(int j=0;j<13;j++)std::printf(" %.2f/%.2f",x[j],y[j]);
    std::puts("");
    std::sort(x.begin(),x.end());
    std::sort(y.begin(),y.end());
    std::printf("STATE_BENCH %s local_ns=%.3f global_ns=%.3f speedup=%.3f iterations=%d/%d\n",
        name,x[6],y[6],x[6]/y[6],na,nb);
}
static void performance(){
    U err=0;
    for(U n:{4096,65536}){
        Memory bytes(n);
        auto delta=[&](auto f){
            return [&,f](U i){return f(bytes.data(),n,&err,0,n,3,(i*1237)&(n-1),i+5);};
        };
        int count=(32*1024*1024)/int(n);
        bench(n==4096?"fill_store_dot_4096":"fill_store_dot_65536",
              delta(base_energia_delta),delta(mx_energia_delta),count,count);
    }
    Memory x(1);
    auto leap=[&](auto f){
        return [&,f](U i){return f(x.data(),x.size(),&err,1000000,i+7,3,7);};
    };
    bench("affine_1000000",leap(base_salto),leap(mx_salto),4,100000);
    require(!err);
}
int main(int argc,char**){
    if(argc==1)correctness();else performance();
}
