#include "parser.hpp"
#include "interpreter.hpp"
#include "llvm.hpp"
#include "pipeline.hpp"
#include "session.hpp"
#include "mundo_x/mxlang.hpp"
#include <fstream>
#include <iostream>
#include <sstream>

using std::string;
using mx::U;
static void ir(const mx::Program& p) {
    std::cout << "MXIR 1\n";
    for (const auto& f:p.funcs) {
        std::cout<<"fn "<<f.name<<" args="<<f.params<<" regs="<<f.regs<<"\n";
        for (const auto& t:f.code) {
            std::cout<<"  ";
            if (t.dst>=0) std::cout<<"r"<<t.dst<<" = ";
            std::cout<<t.op;
            if(t.op=="const") std::cout<<" "<<t.imm;
            if(t.op=="call") std::cout<<" "<<t.callee;
            for(int r:t.args) std::cout<<" r"<<r;
            if(t.op=="label" || t.op=="jmp" || t.op=="jz") std::cout<<" L"<<t.imm;
            std::cout<<"  # "<<t.line<<"\n";
        }
    }
}
static void header(const mx::Program& p) {
    std::cout<<"#pragma once\n#include <stdint.h>\n#ifdef __cplusplus\nextern \"C\" {\n#endif\n";
    for(const auto& f:p.funcs){
        std::cout<<"uint64_t mx_"<<f.name<<"(uint8_t *mem, uint64_t size, uint64_t *err";
        for(int i=0;i<f.params;i++) std::cout<<", uint64_t a"<<i;
        std::cout<<");\n";
    }
    std::cout<<"#ifdef __cplusplus\n}\n#endif\n";
}
static void help(){
    std::cout<<"MX sistemas 0.6\n"
      "  mx check|plan|ir|llvm|header programa.mx [--local|--raw]\n"
      "  mx run programa.mx funcion [numeros...] [--mem=bytes] [--budget=pasos] [--sparse] [--local|--raw]\n"
      "  mx obj|asm programa.mx salida [--target=arm64|x86_64|host] [--native|--dotprod] [--local|--raw]\n"
      "  mx obj acepta --backend=mx --target=arm64 [--dotprod] o --backend=llvm [--split|--whole]\n"
      "  Opciones de sistemas: --jobs=1..32 --cache=DIR|--no-cache --trace\n"
      "  Selección para ir, plan, header, llvm, obj y asm: --entry=funcion\n"
      "  mx session programa.mx salida.o [--entry=funcion --dotprod --jobs=N] (ARM64, stdin: build, quit)\n"
      "  mx xasm circuito.mx\n";
}
int main(int argc,char** argv) try {
    if(argc<3){help();return argc==2 && string(argv[1])=="--help"?0:2;}
    const string mode(argv[1]), path(argv[2]);
    if(mode=="xasm" && argc==3) {
        std::cout<<mundo_x::compile_mx_file(path).xasm;
        return 0;
    }
    mx::pipeline::Options opt;
    const bool live=mode=="session";
    if(live && (argc<4 || argv[3][0]=='-' || !argv[3][0]))
        throw std::runtime_error("session requiere una ruta de salida");
    string output=live?argv[3]:"";
    bool sparse=false;
    if(mode=="run" && argc>=4)opt.entry=argv[3];
    U mem=65536,budget=10000000;
    std::vector<U> args;
    auto num=[](string s){if(s.empty()) throw std::runtime_error("falta valor numérico"); return mx::frontend::number({s,1,1});};
    if(mode=="run" && argc<4) throw std::runtime_error("falta la función");
    for(int i=(mode=="run" || live)?4:3;i<argc;i++){
        string s=argv[i];
        if(s.rfind("--output=",0)==0 && mode=="a64" && s.size()>9)output=s.substr(9);
        else if(s=="--raw") opt.raw=true;
        else if(s=="--local") opt.local=true;
        else if(s=="--trace") opt.trace=true;
        else if(s.rfind("--jobs=",0)==0){
            auto value=num(s.substr(7));
            if(value<1 || value>32)throw std::runtime_error("se admiten de 1 a 32 trabajadores");
            opt.jobs=unsigned(value);
        }else if(!live && s.rfind("--cache=",0)==0 && s.size()>8) opt.cache_dir=s.substr(8);
        else if(!live && s=="--no-cache") opt.cache_dir.clear();
        else if(s.rfind("--parts=",0)==0 && mode=="llvm" && s.size()>8)opt.parts=s.substr(8);
        else if(s.rfind("--entry=",0)==0 && mode!="run" && mode!="check" && s.size()>8)opt.entry=s.substr(8);
        else if(s=="--sparse" && mode=="run") sparse=true;
        else if(s=="--dotprod" && (mode=="llvm" || mode=="a64" || live)) opt.dot=true;
        else if(mode!="run") throw std::runtime_error("opción inesperada: "+s);
        else if(s.rfind("--mem=",0)==0) mem=num(s.substr(6));
        else if(s.rfind("--budget=",0)==0) budget=num(s.substr(9));
        else args.push_back(num(s));
    }
    if(opt.raw && opt.local) throw std::runtime_error("elige --raw o --local");
    if(live)return mx::session::serve(path,output,opt);
    if(mode!="a64" && mode!="check" && mode!="header" && mode!="llvm" && mode!="ir" && mode!="plan" && mode!="run"){
        help();return 2;
    }
    const auto src=mx::files::source(path);
    // An identical complete input needs no intermediate reads. Diagnostic
    // builds still audit and repair individual cache entries. Split LLVM has
    // side effects (shards) and therefore never takes the whole-result path.
    const bool reuse=!opt.cache_dir.empty() && !opt.trace && opt.parts.empty() &&
                     (mode=="a64" || mode=="llvm");
    const mx::cache::Store results(reuse?opt.cache_dir:"");
    string key;
    auto deliver=[&](std::string_view bytes){
        if(!output.empty()){
            mx::files::publish(path,output,bytes);
            return 0;
        }
        std::cout.write(bytes.data(),bytes.size());
        return std::cout.flush().good()?0:1;
    };
    if(mode=="a64" && opt.cache_dir.empty()){
        auto bytes=mx::a64::compile_once(src,opt,std::cerr);
        return deliver(mx::session::view(bytes));
    }
    if(reuse){
        mx::cache::Writer input;
        input.text(mode);input.text(opt.entry);
        input.num(opt.raw);input.num(opt.local);input.num(opt.dot);
        input.text(src);
        key="result-"+mx::cache::digest(input.data);
        string artifact;
        if(results.get(key,artifact))return deliver(artifact);
    }
    auto compilation=mx::pipeline::build(src,opt,mode);
    const auto& p=compilation.program;
    const auto& stats=compilation.stats;
    if(mode=="a64"){
        auto bytes=mx::a64::object(compilation,opt,std::cerr);
        if(opt.trace)compilation.trace.print(std::cerr,opt);
        auto data=mx::session::view(bytes);
        if(reuse)results.put(key,string(data));
        return deliver(data);
    }
    if(opt.trace)compilation.trace.print(std::cerr,opt);
    if(mode=="plan"){
        const auto& g=stats.graph;
        std::cout<<"modo="<<(opt.raw?"raw":opt.local?"local":"global")
                 <<" fondo_local="<<stats.background
                 <<" aristas="<<g.edges<<" uniones="<<g.joins<<" visitas="<<g.visits
                 <<" expandidas="<<g.inlined<<" laplace="<<g.loops
                 <<" dot="<<g.reductions<<" find="<<g.searches<<" sitios="<<g.sites
                 <<" sin_reducir="<<g.fallback<<" limite="<<g.budget<<"\n";
        for(auto& s:g.notes)std::cout<<s<<"\n";
    } else if(mode=="ir") {
        ir(p);
        std::cerr<<"constantes="<<stats.constants<<" reutilizadas="<<stats.reuse
                 <<" permutaciones="<<stats.permutations<<" fondo="<<stats.background
                 <<" eliminadas="<<stats.dead<<"\n";
    } else if(mode=="llvm"){
        if(reuse)results.put(key,compilation.llvm);
        return deliver(compilation.llvm);
    }
    else if(mode=="header") header(p);
    else if(mode=="check") std::cout<<"OK funciones="<<p.funcs.size()<<"\n";
    else if(mode=="run"){
        U err=0,v=0;
        if(sparse){
            mx::SparseMemory bytes(mem);
            v=mx::interpret_sparse(p,argv[3],args,bytes,err,budget);
            std::cerr<<"tramos="<<bytes.runs()<<" bytes_logicos="<<bytes.size()<<"\n";
        } else {
            if(mem>64*1024*1024) throw std::runtime_error("máximo denso de 64 MiB, usa --sparse");
            std::vector<std::uint8_t> bytes(mem,0);
            v=mx::interpret(p,argv[3],args,bytes,err,budget);
        }
        if(err){std::cerr<<"MX trap="<<err<<"\n";return 3;}
        std::cout<<v<<"\n";
    } else {help();return 2;}
    return std::cout.good()?0:1;
} catch(const std::exception& e) {
    std::cerr<<"MX "<<(argc>2?argv[2]:"")<<":"<<e.what()<<"\n";
    return 1;
}
