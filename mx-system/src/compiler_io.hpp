#pragma once
#include <array>
#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cerrno>
#include <fcntl.h>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace mx::files {
using std::string;
inline string source(const string& path){
    std::ifstream file(path,std::ios::binary);
    if(!file)throw std::runtime_error("no se puede leer "+path);
    std::array<char,16384> block;
    string s;
    do {
        file.read(block.data(),block.size());
        if(file.bad() || s.size()+file.gcount()>1048576)
            throw std::runtime_error("fuente ilegible o superior a 1 MiB");
        s.append(block.data(),std::size_t(file.gcount()));
    }while(file);
    return s;
}

struct Descriptor {
    int fd;
    ~Descriptor(){if(fd>=0)::close(fd);}
};

inline bool same_bytes(const string& path,std::string_view bytes){
    Descriptor in{::open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK)};
    struct stat st{};
    if(in.fd<0 || ::fstat(in.fd,&st) || !S_ISREG(st.st_mode) ||
       std::uint64_t(st.st_size)!=bytes.size())return false;
    std::array<char,16384> block;
    while(!bytes.empty()){
        auto n=::read(in.fd,block.data(),std::min(block.size(),bytes.size()));
        if(n<0 && errno==EINTR)continue;
        if(n<=0 || bytes.substr(0,n)!=std::string_view(block.data(),n))return false;
        bytes.remove_prefix(n);
    }
    return true;
}

// Keep a valid previous object on every write failure. Check the actual bytes
// rather than timestamps so a changed output can always be repaired.
inline bool publish(const string& src,const string& dest,std::string_view bytes){
    struct stat a{},b{};
    if(::stat(src.c_str(),&a) || (!::stat(dest.c_str(),&b) &&
       ((a.st_dev==b.st_dev && a.st_ino==b.st_ino) || !S_ISREG(b.st_mode))))
        throw std::runtime_error("ruta de salida no válida");
    if(same_bytes(dest,bytes))return false;
    string tmp=dest+".tmp.XXXXXX";
    Descriptor out{::mkstemp(tmp.data())};
    if(out.fd<0)throw std::runtime_error("no se pudo crear el objeto temporal");
    try {
        while(!bytes.empty()){
            auto n=::write(out.fd,bytes.data(),bytes.size());
            if(n<0 && errno==EINTR)continue;
            if(n<=0)throw std::runtime_error("escritura incompleta del objeto");
            bytes.remove_prefix(n);
        }
        int rc=::close(out.fd);out.fd=-1;
        if(rc || ::rename(tmp.c_str(),dest.c_str()))
            throw std::runtime_error("no se pudo publicar el objeto");
    }catch(...){::unlink(tmp.c_str());throw;}
    return true;
}
} // namespace mx::files
