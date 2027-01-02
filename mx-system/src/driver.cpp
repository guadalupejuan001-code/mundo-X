// The normal ARM64 invocation links only what a clean build needs. The
// extended driver handles explicit cache, LLVM, interpreter and session
// requests. Neither executable stays alive after an object build.
#include "arm64/backend.hpp"
#include "compiler_io.hpp"
#include <iostream>

namespace {
using std::string;
using std::string_view;

int extended(int argc,char** argv){
    const auto script=std::filesystem::read_symlink("/proc/self/exe")
        .parent_path().parent_path()/"driver.sh";
    string bash="/bin/bash", path=script.string();
    std::vector<char*> args{bash.data(),path.data()};
    args.insert(args.end(),argv+1,argv+argc);
    args.push_back(nullptr);
    ::execv(bash.c_str(),args.data());
    throw std::runtime_error("no se pudo abrir el controlador extendido");
}
}

int main(int argc,char** argv)try{
    if(argc<4 || string_view(argv[1])!="obj")return extended(argc,argv);
    mx::pipeline::Options opt;
    string_view target="host",backend="auto";
    bool use_cache=false;
    for(int i=4;i<argc;++i){
        const string_view s=argv[i];
        if(s=="--no-cache")use_cache=false;
        else if(s.size()>8 && s.substr(0,8)=="--cache=")use_cache=true;
        else if(s=="--target=arm64" || s=="--target=x86_64" || s=="--target=host")
            target=s.substr(9);
        else if(s=="--backend=mx" || s=="--backend=llvm")backend=s.substr(10);
        else if(s=="--raw")opt.raw=true;
        else if(s=="--local")opt.local=true;
        else if(s=="--dotprod")opt.dot=true;
        else if(s=="--trace")opt.trace=true;
        else if(s.size()>8 && s.substr(0,8)=="--entry=")opt.entry=s.substr(8);
        else if(s.substr(0,7)=="--jobs="){
            auto n=mx::frontend::number({string(s.substr(7)),1,1});
            if(!n || n>32)throw std::runtime_error("se admiten de 1 a 32 trabajadores");
            opt.jobs=unsigned(n);
        }else return extended(argc,argv);
    }
#if defined(__aarch64__) && !defined(__AARCH64EB__)
    if(target=="host")target="arm64";
#endif
    if(use_cache || backend=="llvm" || target!="arm64")return extended(argc,argv);
    if(opt.raw && opt.local)throw std::runtime_error("elige --raw o --local");
    if(!argv[3][0] || argv[3][0]=='-')throw std::runtime_error("ruta de salida no válida");
    const auto code=mx::a64::compile_once(mx::files::source(argv[2]),opt,std::cerr);
    mx::files::publish(argv[2],argv[3],{reinterpret_cast<const char*>(code.data()),code.size()});
    return 0;
}catch(const std::exception& e){
    std::cerr<<"MX "<<(argc>2?argv[2]:"")<<":"<<e.what()<<"\n";
    return 1;
}
