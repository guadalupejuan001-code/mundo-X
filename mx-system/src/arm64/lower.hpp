#pragma once
#include "frame.hpp"
#include "patterns.hpp"
#include "ops.hpp"

namespace mx::a64 {
enum class Route { general,movbe,affine };
struct Product {Symbol symbol;Route route;};
inline Word binary(const std::string& op){
    if(op=="+")return 0x8b000000u;
    if(op=="-")return 0xcb000000u;
    if(op=="*")return 0x9b007c00u;
    if(op=="&")return 0x8a000000u;
    if(op=="|")return 0xaa000000u;
    if(op=="^")return 0xca000000u;
    if(op=="<<")return 0x9ac02000u;
    if(op==">>")return 0x9ac02400u;
    if(op=="rotr")return 0x9ac02c00u;
    return 0;
}

// Join single-use values within a basic block. Nothing is moved past
// another operation, a branch target, an effect or a potential trap.
inline void combine(Function& src){
    std::vector<int> defs(src.regs),uses(src.regs);
    for(int i=0;i<src.params;++i)defs[i]=1;
    for(auto& t:src.code){
        if(t.dst>=0)++defs[t.dst];
        for(int i:t.args)++uses[i];
    }
    std::size_t write=0;
    for(std::size_t i=0;i<src.code.size();i++){
        auto& t=src.code[i];
        auto disposable=[&]{
            return t.dst>=0 && defs[t.dst]==1 && uses[t.dst]==1 && i+1<src.code.size();
        };
        if(disposable() && t.op=="*"){
            const auto& next=src.code[i+1];
            if(next.op=="+" && (next.args[0]==t.dst || next.args[1]==t.dst)){
                t.op="a64.madd";
                t.args.push_back(next.args[next.args[0]==t.dst?1:0]);
                t.dst=next.dst;++i;
            }
        }
        if(disposable()){
            const auto& next=src.code[i+1];
            if(next.op=="mov" && next.args[0]==t.dst && next.dst!=t.dst &&
               (binary(t.op) || t.op=="a64.madd" || t.op=="const" || t.op=="mov" ||
                t.op.rfind("load",0)==0)){
                t.dst=next.dst;++i;
            }else if(next.op=="jz" && next.args[0]==t.dst){
                if(t.op=="==" || t.op=="!=" || t.op==">=" || t.op=="<" ||
                   t.op==">" || t.op=="<=" || t.op=="&"){
                    t.callee=t.op;t.op="a64.branch";t.dst=-1;t.imm=next.imm;
                    ++i;
                }
            }
        }
        if(&src.code[write]!=&t)src.code[write]=std::move(t);
        ++write;
    }
    src.code.resize(write);
}

// Only eliminate a literal if the immediately following instruction is
// its sole consumer. Labels and alternate entries cannot split this pair.
inline std::vector<bool> immediate_pairs(const Function& f){
    std::vector<unsigned> defs(f.regs),uses(f.regs);
    for(int i=0;i<f.params;i++)defs[i]=1;
    for(auto& t:f.code){
        if(t.dst>=0)++defs[t.dst];
        for(int r:t.args)++uses[r];
    }
    std::vector<bool> result(f.code.size());
    for(std::size_t i=1;i<f.code.size();i++){
        auto& literal=f.code[i-1];
        auto& t=f.code[i];
        if(literal.op!="const" || literal.imm>4095 || defs[literal.dst]!=1 ||
           uses[literal.dst]!=1 || t.args.size()!=2 || t.args[1]!=literal.dst)continue;
        result[i-1]=t.op=="+" || t.op=="-" || (t.op=="a64.branch" && t.callee!="&");
    }
    return result;
}

inline Product lower(Function source,bool dotprod){
    auto pattern=patterns::match(source);
    if(pattern.bytes)return {patterns::movbe(source,pattern),Route::movbe};
    if(auto simple=patterns::affine(source))return {std::move(*simple),Route::affine};
    combine(source);
    const auto& f=source;
    Code a("mx_"+f.name);
    a.reserve(f.code.size());
    Frame frame(f);
    std::map<U,int> labels;
    for(auto& t:f.code)if(t.op=="label")labels.emplace(t.imm,a.label());
    int done=a.label(),propagate=a.label();
    frame.prologue(a,f.params);
    auto operand=[&](int v,unsigned temp){
        auto r=frame.homes.at(v).reg;
        if(r)return r;
        frame.get(a,temp,v);return temp;
    };
    auto paired=immediate_pairs(f);
    // Resolve a branch to another unconditional branch without skipping
    // the liveness analysis of the original loop or deleting any labels.
    std::map<U,U> redirects;
    for(std::size_t i=f.code.size();i>1;--i){
        auto& prev=f.code[i-2];auto& next=f.code[i-1];
        if(prev.op!="label")continue;
        if(next.op=="jmp")redirects.emplace(prev.imm,next.imm);
        if(next.op=="label" && redirects.count(next.imm))
            redirects.emplace(prev.imm,redirects.at(next.imm));
    }
    for(std::size_t i=0;i<f.code.size();++i){
        auto& t=f.code[i];
        if(t.op=="nop" || paired[i])continue;
        bool literal=i>0 && paired[i-1];
        unsigned imm=literal?unsigned(f.code[i-1].imm):0;
        auto target=[&]{return labels.at(redirects.count(t.imm)?redirects.at(t.imm):t.imm);};
        if(t.op=="label"){a.bind(labels.at(t.imm));continue;}
        if(t.op=="jmp"){a.b(target());continue;}
        if(t.op=="jz"){a.cbz(operand(t.args.at(0),9),target());continue;}
        if(t.op=="a64.branch"){
            unsigned x=operand(t.args[0],9);
            auto& cmp=t.callee;
            unsigned inv=cmp=="=="?1:cmp=="!="?0:cmp==">="?3:cmp=="<"?2:
                         cmp==">"?9:cmp=="<="?8:0;
            if(literal && imm==0 && (inv==0 || inv==9)){a.cbz(x,target());continue;}
            if(literal && imm==0 && (inv==1 || inv==8)){a.cbnz(x,target());continue;}
            if(literal)a.put(0xf100001fu|(imm<<10)|(x<<5));
            else{
                unsigned y=operand(t.args[1],10);
                a.put((cmp=="&"?0xea00001fu:0xeb00001fu)|(y<<16)|(x<<5));
            }
            a.cond(inv,target());
            continue;
        }
        if(t.op=="ret"){
            frame.get(a,0,t.args.at(0));
            if(&t!=&f.code.back())a.b(done);
            continue;
        }
        if(t.op=="call"){
            for(unsigned i=0;i<3;++i)a.mov(i,19+i);
            for(unsigned i=0;i<t.args.size();++i){
                if(i<5)frame.get(a,3+i,t.args[i]);
                else Frame::stack(a,false,operand(t.args[i],9),i-5);
            }
            a.call(t.callee);
            a.put(0xf94002a9u); // ldr x9,[x21]
            a.cbnz(9,propagate);
            frame.set(a,t.dst,0);
            continue;
        }
        unsigned dst=t.dst<0?0:frame.homes.at(t.dst).reg;
        unsigned result=dst?dst:9u;
        if(literal){
            unsigned x=operand(t.args[0],9);
            a.put((t.op=="+"?0x91000000u:0xd1000000u)|(imm<<10)|(x<<5)|result);
        }else if(t.op.rfind("load",0)==0 || t.op.rfind("store",0)==0){
            unsigned offset=operand(t.args[0],9);
            unsigned value=t.op[0]=='l'?result:operand(t.args[1],10);
            ops::memory(a,t.op,offset,value);
        }else if(t.op=="const")a.imm(result,t.imm);
        else if(t.op=="mov")frame.get(a,result,t.args.at(0));
        else if(t.op=="a64.madd"){
            unsigned x=operand(t.args[0],9),y=operand(t.args[1],10),z=operand(t.args[2],11);
            a.put(0x9b000000u|(y<<16)|(z<<10)|(x<<5)|result);
        }else if(auto op=binary(t.op)){
            unsigned x=operand(t.args.at(0),9);
            unsigned y=operand(t.args.at(1),10);
            a.put(op|(y<<16)|(x<<5)|result);
        }else{
            if(t.args.size()>3)throw std::runtime_error("aridad ARM64 inválida");
            for(unsigned i=0;i<t.args.size();++i)frame.get(a,9+i,t.args[i]);
            operation(a,t,dotprod);
            result=9;
        }
        if(t.dst>=0)frame.set(a,t.dst,result);
    }
    a.bind(done);
    frame.epilogue(a);
    for(auto fault:{a.range_error,a.division_error})if(a.used(fault)){
        a.bind(fault);
        a.imm(9,fault==a.range_error?1:2);
        a.put(0xf9000009u|((a.context_base+2)<<5)); // str x9,[err]
        a.b(propagate);
    }
    if(a.used(propagate)){
        a.bind(propagate);
        a.mov(0,31);
        a.b(done);
    }
    return {a.finish(),Route::general};
}
} // namespace mx::a64
