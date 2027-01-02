#pragma once
#include "../ir.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <utility>

namespace mx::a64 {
using Word=std::uint32_t;
struct Relocation { std::size_t word; std::string target; };
struct Symbol {
    std::string name;
    std::vector<Word> words;
    std::vector<Relocation> calls;
};

// All offsets are measured in words here. The ELF writer converts to bytes.
// Long conditional edges are relaxed to an inverted condition plus B.
class Code {
    static constexpr std::size_t unset=std::numeric_limits<std::size_t>::max();
    std::vector<std::size_t> positions;
    struct Jump { std::size_t at; int target; Word ins; bool far=false; };
    std::vector<Jump> jumps;
    Symbol symbol;
    void edge(int to,Word opcode){
        jumps.push_back({symbol.words.size(),to,opcode,false});
        put(opcode);
    }
    static bool fits(std::int64_t delta,unsigned bits) {
        auto bound=std::int64_t(1)<<(bits-1);
        return -bound<=delta && delta<bound;
    }
public:
    int range_error,division_error;
    unsigned context_base=19; // X0 for leaves, X19 if preserved across calls
    explicit Code(std::string name):symbol{std::move(name),{},{}},
        range_error(label()),division_error(label()){}
    void reserve(std::size_t words){symbol.words.reserve(words);}
    void put(Word instruction){symbol.words.push_back(instruction);}
    int label(){positions.push_back(unset);return int(positions.size()-1);}
    void bind(int id){
        if(positions.at(id)!=unset)throw std::runtime_error("etiqueta ARM64 duplicada");
        positions.at(id)=symbol.words.size();
    }
    bool used(int id)const {return std::any_of(jumps.begin(),jumps.end(),[id](const Jump& e){return e.target==id;});}
    void b(int id){edge(id,0x14000000u);}
    void cond(unsigned condition,int id){edge(id,0x54000000u|condition);}
    void cbz(unsigned reg,int id){edge(id,0xb4000000u|reg);}
    void cbnz(unsigned reg,int id){edge(id,0xb5000000u|reg);}
    void call(const std::string& name){
        symbol.calls.push_back({symbol.words.size(),"mx_"+name});
        put(0x94000000u);
    }
    void mov(unsigned dst,unsigned src){
        if(dst!=src)put(0xaa0003e0u|(src<<16)|dst);
    }
    void imm(unsigned reg,U v){
        // Choose MOVN or MOVZ by the number of remaining 16-bit pieces.
        unsigned zeros=0,ones=0;
        for(int j=0;j<64;j+=16){
            auto chunk=(v>>j)&0xffff;
            zeros+=chunk==0;ones+=chunk==0xffff;
        }
        bool invert=ones>zeros,first=true;
        for(int k=0;k<4;k++){
            Word val=Word(v>>(16*k))&0xffff;
            if(val==(invert?0xffffu:0u) && !(k==3 && first))continue;
            Word opcode=first?(invert?0x92800000u:0xd2800000u):0xf2800000u;
            if(first && invert)val^=0xffff;
            put(opcode|(Word(k)<<21)|(val<<5)|reg);
            first=false;
        }
    }
    Symbol finish(){
        auto& words=symbol.words;
        // A local branch cannot exceed the function size. Most functions
        // fit in the shortest branch range and need no relaxation table.
        if(words.size()<(std::size_t(1)<<18)){
            for(const auto& j:jumps){
                const auto dest=positions.at(j.target);
                if(dest==unset)throw std::runtime_error("salto ARM64 sin destino");
                Word delta=Word(dest)-Word(j.at);
                words[j.at]=j.ins|(j.ins==0x14000000u ? delta&0x03ffffffu : (delta&0x7ffffu)<<5);
            }
            return std::move(symbol);
        }
        std::vector<std::size_t> extra(words.size()+1);
        auto distance=[&](const Jump& j){
            auto dst=positions.at(j.target);
            if(dst==unset)throw std::runtime_error("salto ARM64 sin destino");
            return std::int64_t(dst+extra.at(dst))-std::int64_t(j.at+extra.at(j.at));
        };
        bool changed;
        do{
            changed=false;
            for(auto& j:jumps)if(!j.far && j.ins!=0x14000000u && !fits(distance(j),19)){
                j.far=true;changed=true;
            }
            if(changed){
                std::fill(extra.begin(),extra.end(),0);
                for(auto& j:jumps)if(j.far)extra.at(j.at+1)=1;
                for(std::size_t i=1;i<extra.size();++i)extra[i]+=extra[i-1];
            }
        }while(changed);
        if(extra.back()){
            auto n=words.size();
            words.resize(n+extra.back());
            while(n){--n;words[n+extra[n]]=words[n];}
            for(auto& c:symbol.calls)c.word+=extra[c.word];
        }
        for(auto& j:jumps){
            auto pc=j.at+extra[j.at];
            auto d=distance(j);
            if(j.far){
                Word inverse=j.ins^((j.ins&0xff000000u)==0x54000000u?1u:0x01000000u);
                words[pc++]=inverse|(2u<<5);
                --d;
            }
            if(j.far || j.ins==0x14000000u){
                if(!fits(d,26))throw std::runtime_error("salto fuera de rango ARM64");
                words[pc]=0x14000000u|(Word(d)&0x03ffffffu);
            }else words[pc]=j.ins|((Word(d)&0x7ffffu)<<5);
        }
        return std::move(symbol);
    }
};
} // namespace mx::a64
