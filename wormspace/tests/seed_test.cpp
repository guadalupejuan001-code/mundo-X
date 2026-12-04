#include "mundo_x/wormspace_seed.hpp"
#include <cassert>
#include <iostream>
#include <random>
using namespace mundo_x::wormspace;
int main(){
    std::mt19937_64 gen(42);
    for(int i=0;i<10000;i++){auto x=gen();assert(unmix(mix(x))==x);}
    std::uint64_t off=block_size*7ULL,seed=gen();
    auto input=generate(seed,off,block_size);
    auto r=encode(input,off);assert(r[0]==4&&r.size()==9&&decode(r,off,input.size())==input);
    for(unsigned i=0;i<100;i++)input[1234+i*73]^=0xff;
    r=encode(input,off);assert(r[0]==5&&r.size()<600&&decode(r,off,input.size())==input);
    Bytes fill(block_size,0);r=encode(fill,0);assert(r.size()==2&&r[0]==1&&decode(r,0,fill.size())==fill);
    Bytes repeat(block_size);for(size_t i=0;i<repeat.size();i++)repeat[i]=Bytes{3,19,5,77,1}[i%5];
    r=encode(repeat,0);assert(r[0]==2&&r.size()==7&&decode(r,0,repeat.size())==repeat);
    Bytes affine(block_size);for(size_t i=0;i<affine.size();i++)affine[i]=std::uint8_t(17+3*i);
    r=encode(affine,0);assert(r[0]==3&&r.size()==3&&decode(r,0,affine.size())==affine);
    Bytes random(block_size);for(auto& b:random)b=gen();r=encode(random,0);assert(r[0]==0&&decode(r,0,random.size())==random);
    for(size_t n:{0,1,2,7,8,9,15,257,65537}){
        auto x=generate(11,off,n);assert(decode(encode(x,off),off,n)==x);
    }
    bool fail=false;try{decode(Bytes{5,1,0,1,0,0,0,255,255,255,255,1},0,16);}catch(const std::invalid_argument&){fail=true;}assert(fail);
    fail=false;try{decode(Bytes{4,1},0,16);}catch(const std::invalid_argument&){fail=true;}assert(fail);
    std::cout<<"WORMSPACE_SEED_PASS inverse=10000 rules=constant,periodic,affine,counter,exceptions,literal bounds=pass\n";
}
