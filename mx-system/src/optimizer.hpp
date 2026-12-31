#pragma once
#include "ir.hpp"
#include "composer.hpp"
#include "state_graph.hpp"
#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <sstream>
#include <tuple>
#include <utility>

namespace mx {
namespace opt {
using Maybe = std::optional<U>;

inline bool boundary(const std::string& op) {
    return op=="label" || op=="jmp" || op=="jz" || op=="ret";
}
inline bool effect(const std::string& op) {
    return op=="call" || op=="copy" || op=="fill8" || op.compare(0,5,"store")==0;
}
inline bool pure(const std::string& op) {
    // Even unused reads, divisions and bulk operations may trap.
    return !boundary(op) && !effect(op) && op!="find8" && op!="dot_i8" &&
           op.compare(0,4,"load")!=0 && op!="/" && op!="%";
}
inline Maybe fold(const std::string& op, U x, U y) {
    if(op=="mov") return x;
    if(op=="neg") return U(0)-x;
    if(op=="~") return ~x;
    if(op=="!") return !x;
    if(op=="+") return x+y;
    if(op=="-") return x-y;
    if(op=="*") return x*y;
    if(op=="/" && y) return x/y;
    if(op=="%" && y) return x%y;
    if(op=="&") return x&y;
    if(op=="|") return x|y;
    if(op=="^") return x^y;
    if(op=="<<") return x<<(y&63);
    if(op==">>") return x>>(y&63);
    if(op=="==") return x==y;
    if(op=="!=") return x!=y;
    if(op=="<") return x<y;
    if(op=="<=") return x<=y;
    if(op==">") return x>y;
    if(op==">=") return x>=y;
    if(op=="rotl") return (x<<(y&63)) | (x>>((-y)&63));
    if(op=="rotr") return (x>>(y&63)) | (x<<((-y)&63));
    if(op=="bswap16") return __builtin_bswap16(x);
    if(op=="bswap32") return __builtin_bswap32(x);
    if(op=="bswap64") return __builtin_bswap64(x);
    if(op=="popcount") return __builtin_popcountll(x);
    if(op=="clz") return x ? __builtin_clzll(x) : 64;
    if(op=="ctz") return x ? __builtin_ctzll(x) : 64;
    return {};
}

// Each output bit is either zero (-1) or a bit of one unmodified source.
// Unknown or mixed-source expressions fall back to the original instructions.
struct Bits { int source; std::array<int,64> at; };
inline Bits identity(int r) {
    Bits b{r,{}};
    for(int i=0;i<64;i++) b.at[i]=i;
    return b;
}
inline Bits reversed(Bits b, int n) {
    Bits result=b;
    for(int i=0;i<64;i++) result.at[i]=i<n ? b.at[(n-8-(i/8)*8)+(i%8)] : -1;
    return result;
}
struct Stats { unsigned constants=0, reuse=0, permutations=0, background=0, dead=0; state::Report graph; };

inline void run(Function& f, Stats& stat) {
    std::vector<int> defs(f.regs);
    for(auto& t:f.code) if(t.dst>=0) ++defs[t.dst];
    for(int i=0;i<f.params;i++) ++defs[i];
    using Key=std::tuple<std::string,std::vector<int>,U>;
    std::map<Key,int> cache;
    std::map<int,U> known;
    std::map<int,int> alias;
    std::map<int,Bits> bit;
    std::optional<Inst> fill;
    auto reset=[&](){ cache.clear(); known.clear(); alias.clear(); bit.clear(); fill.reset(); };
    auto get=[&](int r)->Maybe{
        auto it=known.find(r);
        return it==known.end()?Maybe{}:Maybe{it->second};
    };
    auto bits=[&](int r){auto a=bit.find(r); return a==bit.end()?identity(r):a->second;};
    for(auto& t:f.code){
        for(int& r:t.args) if(alias.count(r)) r=alias.at(r);
        if(boundary(t.op)){reset();continue;}
        if(effect(t.op)) fill.reset();
        if(t.op=="fill8") fill=t;
        if(t.dst<0) continue;
        if(defs[t.dst]>1){reset();continue;}
        auto literal=[&](U n){t.op="const"; t.imm=n; t.args.clear();};
        auto copy=[&](int r){t.op="mov"; t.imm=0; t.args={r};};
        if(t.op=="find8" && fill && t.args[0]==fill->args[0] && t.args[1]==fill->args[1]){
            // Successful fill validated this exact span. Preserve it and every
            // observable write. A search of the known uniform region is O(1).
            auto a=get(t.args[2]), b=get(fill->args[2]);
            if(a && b){
                if((*a&255)==(*b&255)) literal(0); else copy(t.args[1]);
                ++stat.background;
            } else if(t.args[2]==fill->args[2]){literal(0); ++stat.background;}
            else {
                t.op="uniform_find";
                t.args={fill->args[2],t.args[1],t.args[2]};
                ++stat.background;
            }
        }
        if(t.op=="dot_i8" && fill && t.args[0]==fill->args[0] &&
           t.args[1]==fill->args[0] && t.args[2]==fill->args[1]){
            // Exactly the same validated span, interpreted twice as signed i8.
            t.op="uniform_dot";
            t.args={fill->args[2],t.args[2]};
            ++stat.background;
        }
        if(pure(t.op) || t.op=="/" || t.op=="%"){
            int a=t.args.empty()?-1:t.args[0], b=t.args.size()<2?-1:t.args[1];
            Maybe x=get(a), y=get(b);
            if(x && (b<0 || y)) {
                if(auto v=fold(t.op,*x,y.value_or(0))){literal(*v);++stat.constants;}
            } else if(b>=0){
                if(x && !y && (t.op=="&"||t.op=="|"||t.op=="^"||t.op=="+"||t.op=="*")){
                    std::swap(t.args[0],t.args[1]);std::swap(a,b);std::swap(x,y);
                }
                if((a==b && (t.op=="^" || t.op=="-")) || (y==0 && (t.op=="*"||t.op=="&"))) literal(0);
                else if((y==0 && (t.op=="+"||t.op=="-"||t.op=="^"||t.op=="|"||t.op=="<<"||t.op==">>")) ||
                        (y==1 && (t.op=="*"||t.op=="/")) || (y==~U(0) && t.op=="&") ||
                        (a==b && (t.op=="|"||t.op=="&"))) copy(a);
            }
            std::optional<Bits> p;
            if(t.op=="&" && y){
                p=bits(a);
                for(int i=0;i<64;i++) if(!((*y>>i)&1)) p->at[i]=-1;
            } else if((t.op=="<<" || t.op==">>") && y){
                auto src=bits(a);p=src;
                int d=int(*y&63)*(t.op=="<<" ? -1:1);
                for(int i=0;i<64;i++) p->at[i]=i+d<0 || i+d>=64?-1:src.at[i+d];
            } else if(t.op=="|" || t.op=="^"){
                auto left=bits(a), right=bits(b);
                if(left.source==right.source){
                    p=left;
                    for(int i=0;i<64;i++){
                        int l=left.at[i],r=right.at[i];
                        if(l!=-1 && r!=-1 && l!=r){p.reset();break;}
                        p->at[i]=(l==r && t.op=="^")?-1:std::max(l,r);
                    }
                }
            } else if(t.op=="bswap16" || t.op=="bswap32" || t.op=="bswap64"){
                p=reversed(bits(a), t.op=="bswap16"?16:t.op=="bswap32"?32:64);
            }
            if(p){
                auto init=identity(p->source);
                if(p->at==init.at) {copy(p->source);++stat.permutations;}
                else for(int n:{16,32,64}){
                    if(reversed(init,n).at==p->at){
                        auto op="bswap"+std::to_string(n);
                        if(t.op!=op || t.args[0]!=p->source) ++stat.permutations;
                        t.op=op; t.args={p->source};break;
                    }
                }
                bit[t.dst]=*p;
            }
            if(t.op=="const") known[t.dst]=t.imm;
            if(pure(t.op) && t.op!="mov"){
                auto entry=cache.emplace(Key{t.op,t.args,t.imm},t.dst);
                if(!entry.second){copy(entry.first->second);++stat.reuse;}
            }
            if(t.op=="mov"){
                // No register writes with >1 definition survive a block reset.
                alias[t.dst]=t.args[0];
                if(auto c=get(t.args[0])) known[t.dst]=*c;
                bit[t.dst]=bits(t.args[0]);
            }
        }
    }
    // Fixed point on unused pure definitions. Keep all operations that can
    // report faults, even if their result is algebraically cancelled.
    std::vector<int> users(f.regs);
    for(auto& t:f.code) for(int r:t.args) ++users[r];
    bool again=true;
    while(again){
        again=false;
        for(auto it=f.code.rbegin();it!=f.code.rend();++it){
            if(it->dst<0 || users[it->dst] || !pure(it->op)) continue;
            for(int r:it->args) --users[r];
            it->op="nop"; it->args.clear(); it->dst=-1; ++stat.dead; again=true;
        }
    }
    f.code.erase(std::remove_if(f.code.begin(),f.code.end(),[](const Inst& t){return t.op=="nop";}),f.code.end());
}
} // namespace opt
// Per-function transformations consult the immutable, validated module.
// Separate statistics allow independent workers and deterministic reduction.
inline opt::Stats optimize_one(Function& f,const state::Calls& calls,bool global) {
    opt::Stats s;
    if(global){
        unsigned count=laplace::compose(f);
        s.graph.loops=count;
        if(count)s.graph.notes.push_back(f.name+" laplace="+std::to_string(count));
        calls.expose(f,s.graph);
    }
    opt::run(f,s);
    if(global)state::apply(f,calls,s.graph);
    return s;
}
inline void merge_stats(opt::Stats& a,const opt::Stats& b){
    a.constants+=b.constants;a.reuse+=b.reuse;a.permutations+=b.permutations;
    a.background+=b.background;a.dead+=b.dead;
    auto& x=a.graph;const auto& y=b.graph;
    x.edges+=y.edges;x.visits+=y.visits;x.joins+=y.joins;x.inlined+=y.inlined;
    x.reductions+=y.reductions;x.searches+=y.searches;x.sites+=y.sites;
    x.fallback+=y.fallback;x.budget+=y.budget;x.loops+=y.loops;
    x.notes.insert(x.notes.end(),y.notes.begin(),y.notes.end());
}
inline opt::Stats optimize(Program& p, bool global=true) {
    opt::Stats s;
    const Program original=p;
    state::Calls calls(original);
    for(auto& f:p.funcs)merge_stats(s,optimize_one(f,calls,global));
    return s;
}
} // namespace mx
