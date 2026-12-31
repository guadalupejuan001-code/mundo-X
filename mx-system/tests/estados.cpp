#include "estados.h"
#include <array>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <random>
#include <algorithm>

using U=uint64_t;
static void check(bool b){ if(!b) throw std::runtime_error("diferencia de estado"); }
int main(){
    U err=0;
    constexpr U n=1ULL<<36;
    std::array<uint8_t,72> tiny{};
    auto p=tiny.data();
    check(mx_ejemplo(p,72,&err)==n-3 && err==0);
    check(mx_contar(p,72,&err,7)==2);
    check(mx_leer(p,72,&err,n-1)==8);
    auto old=tiny;
    check(mx_escribir(p,72,&err,3,4)==2 && old==tiny);
    check(mx_escribir(p,72,&err,n,4)==1 && old==tiny);
    check(mx_leer(p,72,&err,n)==256);
    check(mx_escribir(p,72,&err,12,0)==0);
    check(mx_escribir(p,72,&err,3,4)==0);
    check(mx_leer(p,72,&err,12)==0 && mx_leer(p,72,&err,3)==4);
    check(mx_iniciar(p,72,&err,n,0xdd)==0 && mx_contar(p,72,&err,0xdd)==n && err==0);
    check(mx_iniciar(p,23,&err,n,4)==1);
    check(mx_iniciar(p,24,&err,1,0)==0 && mx_escribir(p,24,&err,0,1)==2);
    std::array<uint8_t,257> ref{};
    std::array<uint8_t,24+16*257> table{};
    p=table.data();
    const U s=table.size();
    std::mt19937_64 rng(27031);
    for(unsigned i=0;i<50000;i++){
        if(i%701==0){
            uint8_t bg=rng()%8;
            check(mx_iniciar(p,s,&err,ref.size(),bg)==0);
            ref.fill(bg);
        }
        const unsigned a=rng()%ref.size(), b=rng()%ref.size(), v=rng()%8;
        check(mx_escribir(p,s,&err,a,v)==0);
        ref[a]=v;
        check(mx_leer(p,s,&err,b)==ref[b]);
        check(mx_contar(p,s,&err,v)==U(std::count(ref.begin(),ref.end(),v)));
        check(!err);
    }
    std::puts("MX_STATE_PASS logical=68719476736 table=72 exceptions=3 zeros=68719476733 vs_dense=50000");
}
