#pragma once
#include <openssl/sha.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#ifndef MX_BUILD_ID
#define MX_BUILD_ID "manual-v3-1"
#endif

namespace mx::cache {
using std::string;
inline string digest(std::string_view bytes){
    unsigned char raw[SHA256_DIGEST_LENGTH];
    if(!SHA256(reinterpret_cast<const unsigned char*>(bytes.data()),bytes.size(),raw))
        throw std::runtime_error("no se pudo identificar la unidad");
    static const char hex[]="0123456789abcdef";
    string s;
    s.reserve(sizeof(raw)*2);
    for(auto c:raw){s+=hex[c>>4];s+=hex[c&15];}
    return s;
}

// The cache is local to the user. It never substitutes the current source.
// Each record is bound to the key AND to the compiler sources used by Make.
class Store {
    string root;
    static constexpr std::size_t limit=16u<<20;
    struct File {
        int fd;
        ~File(){if(fd>=0)::close(fd);}
    };
public:
    explicit Store(const string& path) {
        if(path.empty())return;
        std::filesystem::create_directories(path);
        root=(std::filesystem::path(path)/("mxir-v3-" MX_BUILD_ID)).string();
        if(::mkdir(root.c_str(),0700)!=0 && errno!=EEXIST)
            throw std::runtime_error("no se puede crear la caché de MX");
        struct stat st{};
        if(::lstat(root.c_str(),&st) || !S_ISDIR(st.st_mode) || st.st_uid!=::geteuid() || (st.st_mode&077))
            throw std::runtime_error("la caché de MX requiere un directorio privado");
    }
    bool enabled() const {return !root.empty();}
    bool get(const string& key,string& result) const {
        if(!enabled())return false;
        File in{::open((root+"/"+key).c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK)};
        struct stat st{};
        if(in.fd<0 || ::fstat(in.fd,&st)!=0 || !S_ISREG(st.st_mode) || st.st_uid!=::geteuid() ||
           (st.st_mode&077) || st.st_size<64 || std::size_t(st.st_size)>limit+64)return false;
        string record(st.st_size,0);
        for(std::size_t i=0;i<record.size();){
            auto n=::read(in.fd,record.data()+i,record.size()-i);
            if(n<0 && errno==EINTR)continue;
            if(n<=0)return false;
            i+=std::size_t(n);
        }
        auto data=record.substr(64);
        if(record.compare(0,64,digest(key+data)))return false;
        result=std::move(data);
        return true;
    }
    void put(const string& key,const string& data) const {
        if(!enabled() || data.size()>limit)return;
        string record=digest(key+data)+data;
        string dest=root+"/"+key, tmp=root+"/.mx-XXXXXX";
        File out{::mkstemp(tmp.data())};
        if(out.fd<0)return;
        for(std::size_t i=0;i<record.size();){
            auto n=::write(out.fd,record.data()+i,record.size()-i);
            if(n<0 && errno==EINTR)continue;
            if(n<=0){::unlink(tmp.c_str());return;}
            i+=std::size_t(n);
        }
        int rc=::close(out.fd);
        out.fd=-1;
        if(rc!=0 || ::rename(tmp.c_str(),dest.c_str()))::unlink(tmp.c_str());
    }
};

struct Invalid {};
struct Writer {
    string data;
    void num(std::uint64_t x){
        for(int i=0;i<4;i++){data.push_back(char(x&255));x>>=8;}
    }
    void text(const string& v){num(v.size());data+=v;}
};
struct Reader {
    const string& data;
    std::size_t pos=0;
    unsigned num(unsigned limit=0xffffffffu){
        if(data.size()-pos<4)throw Invalid{};
        unsigned n=0;
        for(int i=0;i<4;i++)n|=unsigned(static_cast<unsigned char>(data[pos++]))<<(8*i);
        if(n>limit)throw Invalid{};
        return n;
    }
    string text(unsigned limit=1048576){
        auto count=num(limit);
        if(count>data.size()-pos)throw Invalid{};
        auto s=data.substr(pos,count);
        pos+=count;
        return s;
    }
    void end()const {if(pos!=data.size())throw Invalid{};}
};
} // namespace mx::cache
