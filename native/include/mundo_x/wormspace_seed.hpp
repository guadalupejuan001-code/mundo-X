#pragma once
// Wormspace v1: deterministic, bounded rule-first state projection.
// Extends the InverseMemory idea to blocks; no simulated or physical quantum
// communication and no claim that a seed can encode arbitrary unknown data.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstddef>
#include <stdexcept>
#include <vector>

namespace mundo_x::wormspace {
using Bytes = std::vector<std::uint8_t>;
inline constexpr std::size_t block_size=256*1024;
inline constexpr std::uint64_t gamma=0x9e3779b97f4a7c15ULL;
inline std::uint64_t mix(std::uint64_t x) noexcept {
    x=(x^(x>>30))*0xbf58476d1ce4e5b9ULL;
    x=(x^(x>>27))*0x94d049bb133111ebULL;
    return x^(x>>31);
}
inline std::uint64_t unmix(std::uint64_t x) noexcept {
    x^=x>>31; x^=x>>62; x*=0x319642b2d24d8ec3ULL;
    x^=x>>27; x^=x>>54; x*=0x96de1b173f119089ULL;
    x^=x>>30; x^=x>>60; return x;
}
inline void put(Bytes& out,std::uint64_t x,unsigned n) {
    for(unsigned i=0;i<n;++i)out.push_back(std::uint8_t(x>>(i*8)));
}
inline std::uint64_t get(const Bytes& b,std::size_t& p,unsigned n) {
    if(p>b.size()||n>b.size()-p)throw std::invalid_argument("truncated state");
    std::uint64_t x=0; for(unsigned i=0;i<n;++i)x|=std::uint64_t(b[p++])<<(8*i); return x;
}
inline void check_span(std::uint64_t off,std::size_t n) {
    if(n>block_size || off>UINT64_MAX-n)throw std::invalid_argument("state span");
}
struct Rule {
    // Wire types: 1 constant, 2 periodic seed, 3 affine byte, 4 counter seed.
    unsigned kind=1;
    Bytes pattern{0};
    std::uint64_t seed=0;
    std::uint8_t at(std::uint64_t off,std::size_t i) const noexcept {
        switch(kind) {
        case 1:return pattern[0];
        case 2:return pattern[i%pattern.size()];
        case 3:return std::uint8_t(pattern[0]+std::uint64_t(i)*pattern[1]);
        case 4:{auto address=off+i; return std::uint8_t(mix(seed+gamma*(address/8+1))>>(8*(address%8)));}
        default:return 0;
        }
    }
    Bytes descriptor() const {
        Bytes b{std::uint8_t(kind)};
        if(kind==2)b.push_back(std::uint8_t(pattern.size()));
        if(kind==4)put(b,seed,8);else b.insert(b.end(),pattern.begin(),pattern.end());
        return b;
    }
    Bytes materialize(std::uint64_t off,std::size_t n) const {
        check_span(off,n); Bytes out(n);
        if(kind==1){std::fill(out.begin(),out.end(),pattern[0]);return out;}
        if(kind==4){
            for(std::size_t i=0;i<n;){
                const auto addr=off+i;const auto w=mix(seed+gamma*(addr/8+1));
                for(unsigned j=unsigned(addr%8);j<8&&i<n;++j)out[i++]=std::uint8_t(w>>(8*j));
            }
        } else for(std::size_t i=0;i<n;++i)out[i]=at(off,i);
        return out;
    }
};
inline Rule read_rule(const Bytes& record,std::size_t& pos) {
    Rule r;r.kind=unsigned(get(record,pos,1));r.pattern.clear();
    if(r.kind==4){r.seed=get(record,pos,8);return r;}
    unsigned n=r.kind==1?1:r.kind==3?2:r.kind==2?unsigned(get(record,pos,1)):0;
    if(!n||n>64)throw std::invalid_argument("unknown rule or period");
    for(unsigned i=0;i<n;++i)r.pattern.push_back(std::uint8_t(get(record,pos,1)));
    return r;
}
inline Bytes decode(const Bytes& record,std::uint64_t off,std::size_t n) {
    check_span(off,n);
    if(record.empty()||record.size()>block_size+1)throw std::invalid_argument("state record bounds");
    if(record[0]==0){
        if(record.size()!=n+1)throw std::invalid_argument("literal length");
        return Bytes(record.begin()+1,record.end());
    }
    std::size_t pos=record[0]==5?1:0;
    const auto rule=read_rule(record,pos);auto result=rule.materialize(off,n);
    if(record[0]==5){
        const auto count=get(record,pos,4);
        if(count>n||count>8192||count>(record.size()-pos)/5)throw std::invalid_argument("exception count");
        std::uint64_t previous=0;
        for(std::uint64_t i=0;i<count;++i){
            const auto at=get(record,pos,4);
            if(at>=n||(i&&at<=previous))throw std::invalid_argument("exception index");
            result[std::size_t(at)]=std::uint8_t(get(record,pos,1)); previous=at;
        }
    }
    if(pos!=record.size())throw std::invalid_argument("trailing state bytes");
    return result;
}
inline Bytes encode(const Bytes& raw,std::uint64_t off) {
    const auto n=raw.size();check_span(off,n);
    Bytes best{0};best.insert(best.end(),raw.begin(),raw.end());if(!n)return best;
    // Only select a rule after exact comparison with the original block.
    const auto consider=[&](const Rule& rule){
        auto desc=rule.descriptor();if(desc.size()>=best.size())return;
        // Bounded sampling rejects unsuitable candidates early. It is only a
        // heuristic for selection, never evidence that a rule matches.
        unsigned bad=0;
        for(unsigned i=0;i<32;++i){const auto at=std::size_t(i)*n/32;if(raw[at]!=rule.at(off,at)&&++bad>6)return;}
        auto projected=rule.materialize(off,n);Bytes patches;
        std::uint32_t count=0;
        for(std::size_t i=0;i<n;++i)if(raw[i]!=projected[i]){
            if(++count>8192||desc.size()+5+std::size_t(count)*5>=best.size())return;
            put(patches,i,4);patches.push_back(raw[i]);
        }
        if(!count){best=std::move(desc);return;}
        Bytes b{5};b.insert(b.end(),desc.begin(),desc.end());put(b,count,4);
        b.insert(b.end(),patches.begin(),patches.end());if(b.size()<best.size())best=std::move(b);
    };
    std::array<unsigned,256> freq{};
    for(auto b:raw)++freq[b];
    auto mode=std::uint8_t(std::max_element(freq.begin(),freq.end())-freq.begin());
    consider(Rule{1,Bytes{mode},0});
    if(best.size()==2)return best;
    if(n>=2)consider(Rule{3,Bytes{raw[0],std::uint8_t(raw[1]-raw[0])},0});
    // Try exact/near-periodic rules, ordered by their encoded length.
    for(unsigned p=2;p<=64&&p<n&&p+2<best.size();++p)
        consider(Rule{2,Bytes(raw.begin(),raw.begin()+p),0});
    if(n>=8&&off%8==0&&best.size()>9){
        // The generator is invertible on each 64-bit word. Recover candidate
        // seeds from several actual words instead of searching 2^64 seeds.
        const std::array<std::size_t,3> at{0,(n/16)*8,(n/8-1)*8};
        for(auto start:at){
            std::size_t pos=start;auto word=get(raw,pos,8);
            auto seed=unmix(word)-gamma*((off+start)/8+1);
            consider(Rule{4,{},seed});
        }
    }
    return best;
}
inline Bytes generate(std::uint64_t seed,std::uint64_t off,std::size_t n) {
    return Rule{4,{},seed}.materialize(off,n);
}
} // namespace mundo_x::wormspace
