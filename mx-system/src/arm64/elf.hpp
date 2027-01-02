#pragma once
#include "code.hpp"
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace mx::a64 {
// ELF64 little-endian relocatable. Consume functions in source order, even
// when separate workers finished emitting them in a different order.
template<class Get> inline std::vector<std::uint8_t> elf_view(std::size_t count,Get get) {
    using U = std::uint64_t;
    constexpr unsigned text_id=1, symtab_id=2, strtab_id=3, shstrtab_id=4;
    constexpr unsigned first_global=2;  // STN_UNDEF and the local mapping symbol $x
    constexpr unsigned call26=283;      // R_AARCH64_CALL26
    if(!count || count>0xffffffffu-first_global)
        throw std::invalid_argument("cantidad de funciones ELF inválida");

    std::vector<std::uint8_t> out;
    std::size_t capacity=1024+count*64;
    for(std::size_t i=0;i<count;++i)capacity+=get(i).words.size()*4+get(i).calls.size()*24;
    out.reserve(capacity);
    auto put=[&](U x,unsigned n){
        for(unsigned i=0;i<n;++i){out.push_back(std::uint8_t(x));x>>=8;}
    };
    auto align8=[&]{while(out.size()%8)out.push_back(0);};
    auto add_string=[](std::string& table,const std::string& s)->U{
        const U pos=table.size();
        if(pos+s.size()+1>0xffffffffULL)throw std::length_error("tabla ELF demasiado grande");
        table+=s;table+='\0';
        return pos;
    };
    // Reserve the section header offset and count until the layout is known.
    out={0x7f,'E','L','F',2,1,1};
    out.resize(16);
    put(1,2);put(183,2);put(1,4);       // ET_REL, EM_AARCH64, EV_CURRENT
    out.resize(52);
    put(64,2);put(0,4);put(64,2);put(0,2);put(shstrtab_id,2);

    const U text=out.size();
    std::vector<U> offsets;
    std::map<std::string,U> indices;
    for(std::size_t i=0;i<count;++i){
        const auto& f=get(i);
        if(f.name.empty() || f.name=="$x" || f.name.find('\0')!=std::string::npos ||
           f.words.empty() || !indices.emplace(f.name,first_global+offsets.size()).second)
            throw std::invalid_argument("función ELF vacía, inválida o repetida");
        while((out.size()-text)%16)put(0xd503201fu,4); // NOP, outside the function's st_size
        offsets.push_back(out.size()-text);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        const auto* bytes=reinterpret_cast<const std::uint8_t*>(f.words.data());
        out.insert(out.end(),bytes,bytes+f.words.size()*4);
#else
        for(auto word:f.words)put(word,4);
#endif
    }
    const U text_size=out.size()-text;
    align8();
    const U rela=out.size();
    for(std::size_t i=0;i<count;++i){
        const auto& f=get(i);
        std::set<std::size_t> seen;
        for(const auto& r:f.calls){
            const auto target=indices.find(r.target);
            if(target==indices.end() || r.word>=f.words.size() ||
               (f.words[r.word]>>26)!=0x25 || !seen.insert(r.word).second)
                throw std::invalid_argument("llamada ELF inválida en "+f.name);
            put(offsets[i]+4ULL*r.word,8);      // r_offset relative to .text
            put((target->second<<32)|call26,8); // r_info
            put(0,8);                            // r_addend
        }
    }
    const U rela_size=out.size()-rela;
    const U symtab=out.size();
    std::string strings(1,'\0');
    auto symbol=[&](const std::string& name,U info,U offset,U size){
        put(add_string(strings,name),4);put(info,1);put(0,1);put(text_id,2);
        put(offset,8);put(size,8);
    };
    out.resize(out.size()+24); // STN_UNDEF
    symbol("$x",0,0,0);
    for(std::size_t i=0;i<count;++i)
        symbol(get(i).name,0x12,offsets[i],4ULL*get(i).words.size()); // GLOBAL FUNC
    const U strtab=out.size();
    out.insert(out.end(),strings.begin(),strings.end());

    const U shstrtab=out.size();
    std::string names(1,'\0');
    for(auto name:{".text",".symtab",".strtab",".shstrtab",".note.GNU-stack"})
        add_string(names,name);
    if(rela_size)add_string(names,".rela.text");
    out.insert(out.end(),names.begin(),names.end());
    align8();
    const U shoff=out.size();
    for(unsigned i=0;i<8;++i)out[40+i]=std::uint8_t(shoff>>(8*i));
    out[60]=rela_size?7:6;

    auto section=[&](const char* name,U type,U flags,U start,U size,U align,
                     U link=0,U info=0,U entsize=0){
        put(names.find(name),4);put(type,4);put(flags,8);put(0,8);
        put(start,8);put(size,8);put(link,4);put(info,4);put(align,8);put(entsize,8);
    };
    out.resize(out.size()+64); // SHT_NULL
    section(".text",1,6,text,text_size,16);
    section(".symtab",2,0,symtab,strtab-symtab,8,strtab_id,first_global,24);
    section(".strtab",3,0,strtab,strings.size(),1);
    section(".shstrtab",3,0,shstrtab,names.size(),1);
    section(".note.GNU-stack",1,0,shoff,0,1);
    if(rela_size)section(".rela.text",4,0x40,rela,rela_size,8,symtab_id,text_id,24);
    return out;
}
inline std::vector<std::uint8_t> elf(const std::vector<Symbol>& funcs){
    return elf_view(funcs.size(),[&](std::size_t i)->const Symbol& {return funcs[i];});
}
} // namespace mx::a64
