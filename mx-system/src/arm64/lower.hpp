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

inline Product lower(const Function& f,bool dotprod){
    auto pattern=patterns::match(f);
    if(pattern.bytes)return {patterns::movbe(f,pattern),Route::movbe};
    if(auto simple=patterns::affine(f))return {std::move(*simple),Route::affine};
    Code a("mx_"+f.name);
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
    for(const auto& t:f.code){
        if(t.op=="nop")continue;
        if(t.op=="label"){a.bind(labels.at(t.imm));continue;}
        if(t.op=="jmp"){a.b(labels.at(t.imm));continue;}
        if(t.op=="jz"){a.cbz(operand(t.args.at(0),9),labels.at(t.imm));continue;}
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
        if(t.op=="const")a.imm(result,t.imm);
        else if(t.op=="mov")frame.get(a,result,t.args.at(0));
        else if(auto op=binary(t.op)){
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
        a.put(0xf90002a9u); // str x9,[x21]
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
