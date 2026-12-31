#include "parser.hpp"
#include "interpreter.hpp"
#include "llvm.hpp"
#include "optimizer.hpp"
#include "mundo_x/mxlang.hpp"
#include <fstream>
#include <iostream>
#include <sstream>

using std::string;
using mx::U;
static string source(const string& path) {
    std::ifstream file(path,std::ios::binary);
    if (!file) throw std::runtime_error("no se puede leer "+path);
    string s(1024*1024+1,0);
    file.read(s.data(),s.size());
    if (file.bad() || file.gcount()==std::streamsize(s.size()))
        throw std::runtime_error("fuente ilegible o superior a 1 MiB");
    s.resize(file.gcount());
    return s;
}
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
    std::cout<<"MX sistemas 0.1\n"
      "  mx check|ir|llvm|header programa.mx [--raw]\n"
      "  mx run programa.mx funcion [numeros...] [--mem=bytes] [--budget=pasos] [--raw]\n"
      "  mx obj|asm programa.mx salida [--target=arm64|x86_64|host] [--native|--dotprod] [--raw]\n"
      "  mx xasm circuito.mx\n";
}
int main(int argc,char** argv) try {
    if(argc<3){help();return argc==2 && string(argv[1])=="--help"?0:2;}
    const string mode(argv[1]), path(argv[2]);
    if(mode=="xasm" && argc==3) {
        std::cout<<mundo_x::compile_mx_file(path).xasm;
        return 0;
    }
    bool raw=false,dot=false;
    U mem=65536,budget=10000000;
    std::vector<U> args;
    auto num=[](string s){if(s.empty()) throw std::runtime_error("falta valor numérico"); return mx::frontend::number({s,1,1});};
    if(mode=="run" && argc<4) throw std::runtime_error("falta la función");
    for(int i=mode=="run"?4:3;i<argc;i++){
        string s=argv[i];
        if(s=="--raw") raw=true;
        else if(s=="--dotprod" && mode=="llvm") dot=true;
        else if(mode!="run") throw std::runtime_error("opción inesperada: "+s);
        else if(s.rfind("--mem=",0)==0) mem=num(s.substr(6));
        else if(s.rfind("--budget=",0)==0) budget=num(s.substr(9));
        else args.push_back(num(s));
    }
    auto p=mx::parse(source(path));
    mx::opt::Stats stats;
    if(!raw) stats=mx::optimize(p);
    if(mode=="ir") {
        ir(p);
        std::cerr<<"constantes="<<stats.constants<<" reutilizadas="<<stats.reuse
                 <<" permutaciones="<<stats.permutations<<" fondo="<<stats.background
                 <<" eliminadas="<<stats.dead<<"\n";
    } else if(mode=="llvm") std::cout<<mx::emit_llvm(p,dot);
    else if(mode=="header") header(p);
    else if(mode=="check") std::cout<<"OK funciones="<<p.funcs.size()<<"\n";
    else if(mode=="run"){
        if(mem>64*1024*1024) throw std::runtime_error("máximo de memoria de la consola: 64 MiB");
        std::vector<std::uint8_t> bytes(mem,0);
        U err=0;
        U v=mx::interpret(p,argv[3],args,bytes,err,budget);
        if(err){std::cerr<<"MX trap="<<err<<"\n";return 3;}
        std::cout<<v<<"\n";
    } else {help();return 2;}
    return std::cout.good()?0:1;
} catch(const std::exception& e) {
    std::cerr<<"MX "<<(argc>2?argv[2]:"")<<":"<<e.what()<<"\n";
    return 1;
}
