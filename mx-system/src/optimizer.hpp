#pragma once
#include "ir.hpp"
#include "composer.hpp"
#include "state_graph.hpp"
#include <algorithm>
#include <array>
#include <functional>
#include <string_view>
#include <optional>
#include <sstream>
#include <utility>

namespace mx {
namespace opt {
using Maybe = std::optional<U>;

inline bool boundary(std::string_view op) {
    return op=="label" || op=="jmp" || op=="jz" || op=="ret";
}
inline bool effect(std::string_view op) {
    return op=="call" || op=="copy" || op=="fill8" || op.compare(0,5,"store")==0;
}
inline bool pure(std::string_view op) {
    // Even unused reads, divisions and bulk operations may trap.
    return !boundary(op) && !effect(op) && op!="find8" && op!="dot_i8" &&
           op.compare(0,4,"load")!=0 && op!="/" && op!="%";
}
inline Maybe fold(std::string_view op, U x, U y) {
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
struct Bits { int source; std::array<std::int8_t,64> at; };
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

// Each pure result is single-assignment in the current block. Retain a
// pointer into the fixed instruction vector and compare the full expression
// on a hash match. No strings or operand arrays are copied into this table.
class Expressions {
    struct Slot { unsigned epoch=0; const Inst* inst=nullptr; };
    std::vector<Slot> slots;
public:
    explicit Expressions(unsigned regs){
        // At most one definition per register can enter the table.
        std::size_t capacity=8;
        while(capacity<2*regs)capacity*=2;
        slots.resize(capacity);
    }
    int find_or_insert(const Inst& t,unsigned epoch) {
        std::size_t h=std::hash<std::string_view>{}(t.op)^std::hash<U>{}(t.imm);
        for(int v:t.args)h=h*1000003u+unsigned(v);
        h^=h>>16;
        for(;;++h){
            auto& slot=slots[h&(slots.size()-1)];
            if(slot.epoch!=epoch){
                slot={epoch,&t};
                return -1;
            }
            const auto& old=*slot.inst;
            if(t.imm==old.imm && t.op==old.op && t.args==old.args)return old.dst;
        }
    }
};

inline void run(Function& f, Stats& stat) {
    std::vector<int> defs(f.regs);
    for(auto& t:f.code) if(t.dst>=0) ++defs[t.dst];
    for(int i=0;i<f.params;i++) ++defs[i];
    // A boundary invalidates facts in constant time. Bit maps are only
    // materialized for actual permutations, never for unrelated operands.
    struct Origin { int source,permutation; };
    struct Fact {
        unsigned epoch=0;
        int alias=-1;
        Maybe number;
        Origin origin{-1,-1};
    };
    std::vector<Fact> facts(f.regs);
    std::vector<Bits> permutations;
    Expressions expressions(f.regs);
    unsigned epoch=1;
    const Inst* fill=nullptr;
    auto reset=[&](){ ++epoch; permutations.clear(); fill=nullptr; };
    auto get=[&](int r)->Maybe{
        return r>=0 && facts[r].epoch==epoch ? facts[r].number : Maybe{};
    };
    auto origin=[&](int r){
        return facts[r].epoch==epoch ? facts[r].origin : Origin{r,-1};
    };
    auto bits=[&](int r){
        const auto o=origin(r);
        return o.permutation<0 ? identity(o.source) : permutations[o.permutation];
    };
    for(auto& t:f.code){
        for(int& r:t.args){
            const auto& fact=facts[r];
            if(fact.epoch==epoch && fact.alias>=0)r=fact.alias;
        }
        // String views let short opcode tests compare length first, even
        // after an earlier fold has changed this instruction in place.
        auto opcode=[&](){return std::string_view(t.op);};
        if(boundary(t.op)){reset();continue;}
        if(effect(t.op)) fill=nullptr;
        if(opcode()=="fill8") fill=&t;
        if(t.dst<0) continue;
        if(defs[t.dst]>1){reset();continue;}
        auto literal=[&](U n){t.op="const"; t.imm=n; t.args.clear();};
        auto copy=[&](int r){t.op="mov"; t.imm=0; t.args={r};};
        if(opcode()=="find8" && fill && t.args[0]==fill->args[0] && t.args[1]==fill->args[1]){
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
        if(opcode()=="dot_i8" && fill && t.args[0]==fill->args[0] &&
           t.args[1]==fill->args[0] && t.args[2]==fill->args[1]){
            // Exactly the same validated span, interpreted twice as signed i8.
            t.op="uniform_dot";
            t.args={fill->args[2],t.args[2]};
            ++stat.background;
        }
        if(pure(t.op) || opcode()=="/" || opcode()=="%"){
            int a=t.args.empty()?-1:t.args[0], b=t.args.size()<2?-1:t.args[1];
            Maybe x=get(a), y=get(b);
            if(x && (b<0 || y)) {
                if(auto v=fold(t.op,*x,y.value_or(0))){literal(*v);++stat.constants;}
            } else if(b>=0){
                if(x && !y && (opcode()=="&"||opcode()=="|"||opcode()=="^"||opcode()=="+"||opcode()=="*")){
                    std::swap(t.args[0],t.args[1]);std::swap(a,b);std::swap(x,y);
                }
                if((a==b && (opcode()=="^" || opcode()=="-")) || (y==0 && (opcode()=="*"||opcode()=="&"))) literal(0);
                else if((y==0 && (opcode()=="+"||opcode()=="-"||opcode()=="^"||opcode()=="|"||opcode()=="<<"||opcode()==">>")) ||
                        (y==1 && (opcode()=="*"||opcode()=="/")) || (y==~U(0) && opcode()=="&") ||
                        (a==b && (opcode()=="|"||opcode()=="&"))) copy(a);
            }
            std::optional<Bits> p;
            if(opcode()=="&" && y){
                p=bits(a);
                for(int i=0;i<64;i++) if(!((*y>>i)&1)) p->at[i]=-1;
            } else if((opcode()=="<<" || opcode()==">>") && y){
                auto src=bits(a);p=src;
                int d=int(*y&63)*(opcode()=="<<" ? -1:1);
                for(int i=0;i<64;i++) p->at[i]=i+d<0 || i+d>=64?-1:src.at[i+d];
            } else if((opcode()=="|" || opcode()=="^") && origin(a).source==origin(b).source){
                auto left=bits(a), right=bits(b);
                p=left;
                for(int i=0;i<64;i++){
                    int l=left.at[i],r=right.at[i];
                    if(l!=-1 && r!=-1 && l!=r){p.reset();break;}
                    p->at[i]=(l==r && opcode()=="^")?-1:std::max(l,r);
                }
            } else if(opcode()=="bswap16" || opcode()=="bswap32" || opcode()=="bswap64"){
                p=reversed(bits(a), opcode()=="bswap16"?16:opcode()=="bswap32"?32:64);
            }
            auto& fact=facts[t.dst];
            fact.epoch=epoch;
            fact.origin={t.dst,-1};
            if(p){
                auto init=identity(p->source);
                if(p->at==init.at) {copy(p->source);++stat.permutations;}
                else for(int n:{16,32,64}){
                    if(reversed(init,n).at==p->at){
                        auto op="bswap"+std::to_string(n);
                        if(opcode()!=op || t.args[0]!=p->source) ++stat.permutations;
                        t.op=op; t.args={p->source};break;
                    }
                }
            }
            if(opcode()=="const")fact.number=t.imm;
            if(opcode()!="mov" && pure(t.op)){
                int prior=expressions.find_or_insert(t,epoch);
                if(prior>=0){copy(prior);++stat.reuse;}
            }
            if(opcode()=="mov"){
                fact.alias=t.args[0];
                if(auto c=get(fact.alias))fact.number=*c;
                fact.origin=origin(fact.alias);
            }else if(p){
                fact.origin={p->source,int(permutations.size())};
                permutations.push_back(*p);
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
