// Mismas entradas y misma interfaz compilada por separado. Sin LTO.
#include "vm.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <random>
#include <stdexcept>
#include <vector>

using U=uint64_t;
using B=uint8_t;
extern "C" {
U c_leer32(B*,U,U*,U);
U c_guardar64(B*,U,U*,U,U);
U c_buscar(B*,U,U*,U,U,U);
U c_limpiar_y_buscar(B*,U,U*,U,U);
U c_regla(B*,U,U*,U,U);
U c_energia(B*,U,U*,U,U,U);
U c_energia_regla(B*,U,U*,U,U,U);
U c_sdot(B*,U,U*,U,U,U);
U c_puntuar(B*,U,U*,U,U,U);
}
using Data=std::vector<B>;
using Clock=std::chrono::steady_clock;
volatile U sink=0;
template<class Fn,class... A>
__attribute__((noinline)) double measure(Fn f,Data& v,U count,U& result,A... args){
    U err=0, val=0;
    const auto t=Clock::now();
    for(U j=0;j<count;j++){
        val+=f(v.data(),v.size(),&err,j&31,args...);
    }
    const auto elapsed=Clock::now()-t;
    if(err) throw std::runtime_error("trap");
    result=val; sink=val;
    return std::chrono::duration<double,std::nano>(elapsed).count()/count;
}
template<class Fn,class... A>
void compare(const char* label,Fn c,Fn mx,U count,const Data& data,A... args){
    constexpr int rounds=16;
    std::array<double,rounds> left{},right{};
    for(int i=-2;i<rounds;i++){
        Data a=data,b=data;
        U x=0,y=0;
        auto run_c=[&]{return measure(c,a,count,x,args...);};
        auto run_mx=[&]{return measure(mx,b,count,y,args...);};
        double t1=0,t2=0;
        if(i%2){t1=run_c();t2=run_mx();}else{t2=run_mx();t1=run_c();}
        if(x!=y || a!=b) throw std::runtime_error(label);
        if(i<0) continue;
        left[i]=t1;right[i]=t2;
        std::printf("RAW %s %d %.6f %.6f\n",label,i,t1,t2);
    }
    auto median=[](auto samples){
        std::sort(samples.begin(),samples.end());
        return (samples[7]+samples[8])/2;
    };
    auto x=median(left), y=median(right);
    std::printf("BENCH %s C_ns=%.5f MX_ns=%.5f C_over_MX=%.4f n=%llu\n",
        label,x,y,x/y,(unsigned long long)count);
}
int main(){
    std::mt19937_64 rng(487);
    Data v(65536);
    for(auto& x:v) x=uint8_t(rng());
    compare("load32",c_leer32,mx_leer32,1000000,v);
    compare("store64",c_guardar64,mx_guardar64,1000000,v,U(0x0102030405060708ULL));
    compare("dot_i8_8192",c_puntuar,mx_puntuar,5000,v,U(16384),U(8192));
#ifdef ENABLE_C_SDOT
    compare("dot_sdot_8192",c_sdot,mx_puntuar,5000,v,U(16384),U(8192));
#endif
    for(auto& x:v) if(x==255) x=0;
    compare("find8_4096_miss",c_buscar,mx_buscar,100000,v,U(4096),U(255));
    compare("fill_search_4096",c_limpiar_y_buscar,mx_limpiar_y_buscar,80000,v,U(4096));
    compare("fill_known_4096",c_regla,mx_limpiar_y_buscar,80000,v,U(4096));
    compare("energy_4096",c_energia,mx_energia,30000,v,U(4096),U(253));
    compare("energy_known_4096",c_energia_regla,mx_energia,30000,v,U(4096),U(253));
}
