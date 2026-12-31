#pragma once
#include "code.hpp"
#include "../optimizer.hpp"
#include <optional>

namespace mx::a64::patterns {
struct Operation { unsigned bytes; bool write; };

// Formas completas. Si hay un efecto adicional o cambia el flujo de datos,
// se conserva la ruta general.
inline Operation match(const mx::Function& f) {
    const auto& v=f.code;
    auto is=[&](size_t i,const std::string& op,int dst,std::vector<int> args) {
        return v[i].op==op && v[i].dst==dst && v[i].args==args;
    };
    for(unsigned bytes:{2u,4u,8u}){
        std::string w=std::to_string(8*bytes);
        if(f.params==1 && v.size()==3 && is(0,"load"+w,1,{0}) &&
           is(1,"bswap"+w,2,{1}) && is(2,"ret",-1,{2}))return {bytes,false};
        if(f.params==2 && v.size()==4 && is(0,"bswap"+w,2,{1}) &&
           is(1,"store"+w,-1,{0,2}) && is(2,"const",3,{}) && !v[2].imm &&
           is(3,"ret",-1,{3}))return {bytes,true};
    }
    return {0,false};
}

// AAPCS64. x0 memoria, x1 longitud, x2 error, x3 desplazamiento, x4 dato.
// x8 temporal. Las funciones no tienen llamadas, pila ni direcciones absolutas.
inline Symbol movbe(const Function& f,Operation pattern){
    auto [bytes,write]=pattern;
    Symbol s{"mx_"+f.name,{},{}};
    auto& v=s.words;
    auto put=[&](Word x){v.push_back(x);};
    constexpr Word ret=0xd65f03c0u, zero=0xaa1f03e0u;
    put(0xeb030028u);                        // subs x8,x1,x3
    put(0xfa402900u | (bytes<<16));          // ccmp x8,#bytes,#0,hs
    auto branch=v.size();
    put(0);                                  // b.lo error
    const Word size=bytes==2?1:bytes==4?2:3;
    const Word access=(size<<30)|0x38236808u; // [x0,x3], registro 8
    const Word rev=bytes==2?0x5ac00400u:bytes==4?0x5ac00800u:0xdac00c00u;
    if(write){
        put(rev | (4u<<5) | 8u);            // rev[16] w8,w4 o rev x8,x4
        put(access);                         // strh/str
        put(zero);
    }else{
        put(access | (1u<<22));              // ldrh/ldr
        put(rev | (8u<<5));                  // rev[16] w0,w8 o rev x0,x8
    }
    put(ret);
    v.at(branch)=0x54000003u | (Word(v.size()-branch)<<5);
    put(0x52800028u);                        // mov w8,#1
    put(zero);
    put(0xf9000048u);                        // str x8,[x2]
    put(ret);
    return s;
}

// Fuse a pure return expression a*b+c, including a composed affine map from
// Laplace. Stop at any effect, unknown branch, runtime fault or extra return.
// Reference nodes are immutable snapshots even for reassigned MX variables.
inline std::optional<Symbol> affine(const Function& f){
    if(f.params>5 || f.code.empty() || f.code.back().op!="ret")return {};
    struct Value { char kind; U n; int x,y; };
    std::vector<Value> nodes;
    std::vector<int> reg(f.regs,-1);
    for(int i=0;i<f.params;++i){
        nodes.push_back({'r',U(3+i),-1,-1});reg[i]=i;
    }
    auto constant=[&](int n){return n>=0 && nodes[n].kind=='k';};
    for(const auto& t:f.code){
        if(t.op=="label" || t.op=="nop")continue;
        int x=t.args.empty()?-1:reg[t.args.front()];
        int y=t.args.size()<2?-1:reg[t.args[1]];
        if(t.op=="jz" && constant(x) && nodes[x].n!=0)continue;
        if(t.op=="ret" && &t==&f.code.back())break;
        if(t.dst<0 || t.op=="call" || t.op=="size" || t.args.size()>2)return {};
        if(t.op=="mov"){reg[t.dst]=x;continue;}
        Value v{'k',0,-1,-1};
        if(t.op=="const")v.n=t.imm;
        else if(constant(x) && (t.args.size()==1 || constant(y))){
            auto c=opt::fold(t.op,nodes[x].n,y<0?0:nodes[y].n);
            if(!c)return {};
            v.n=*c;
        }else if((t.op=="+" || t.op=="*") && x>=0 && y>=0)v={t.op[0],0,x,y};
        else return {};
        reg[t.dst]=int(nodes.size());nodes.push_back(v);
    }
    int root=reg[f.code.back().args.at(0)];
    if(root<0)return {};
    Code a("mx_"+f.name);
    const auto& r=nodes[root];
    if(r.kind=='k')a.imm(0,r.n);
    else if(r.kind=='r')a.mov(0,unsigned(r.n));
    else{
        int mul=root,add=-1;
        if(r.kind=='+'){
            mul=r.x;add=r.y;
            if(nodes[mul].kind!='*')std::swap(mul,add);
        }
        auto& p=nodes[mul];
        auto simple=[&](int i){return nodes[i].kind=='k'||nodes[i].kind=='r';};
        if(p.kind!='*' || !simple(p.x) || !simple(p.y) || (add>=0 && !simple(add)))return {};
        auto value=[&](int i,unsigned temp)->unsigned{
            if(nodes[i].kind=='r')return unsigned(nodes[i].n);
            a.imm(temp,nodes[i].n);return temp;
        };
        unsigned n=value(p.x,9),m=value(p.y,10),k=add<0?31u:value(add,11);
        a.put(0x9b000000u|(m<<16)|(k<<10)|(n<<5)); // madd x0,xn,xm,xk
    }
    a.put(0xd65f03c0u);
    return a.finish();
}
} // namespace mx::a64::patterns
