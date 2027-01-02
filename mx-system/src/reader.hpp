#pragma once
#include "parser.hpp"
#include "parallel.hpp"
#include <algorithm>
#include <string_view>

namespace mx::reader {
using frontend::Call;
using frontend::Unit;
struct Span {
    std::size_t start,end;
    unsigned line,column;
};

inline constexpr std::size_t chunk_size=8192;
namespace detail {
// The only state that affects braces across chunks in this grammar is a
// line comment. Scan as if the first line were code. If it is a continuation
// of a comment, only those braces before the first newline must be ignored.
struct Chunk {
    std::vector<unsigned> braces,starts;
    bool comment=false;
    void scan(std::string_view src,std::size_t begin,std::size_t end){
        for(std::size_t i=begin;i<end;i++){
            char c=src[i];
            if(c=='\n' || c=='\r'){
                if(c=='\n' || i+1==src.size() || src[i+1]!='\n')starts.push_back(unsigned(i+1));
                comment=false;
            } else if(!comment){
                if(c=='#' || (c=='/' && i+1<src.size() && src[i+1]=='/'))comment=true;
                else if(c=='{' || c=='}')braces.push_back(unsigned(i));
            }
        }
    }
};
inline std::size_t skip(std::string_view s,std::size_t i){
    while(i<s.size()){
        const char c=s[i];
        if(c==' ' || c=='\t' || c=='\r' || c=='\n')++i;
        else if(c=='#' || (c=='/' && i+1<s.size() && s[i+1]=='/')){
            i=s.find_first_of("\r\n",i);
            if(i==s.npos)return s.size();
        } else break;
    }
    return i;
}
} // namespace detail

// Only the module header, comments between functions and structural events
// are consulted here. Each function can be parsed or reused independently.
inline std::vector<Span> index(const std::string& src,unsigned jobs) {
    using frontend::error;
    std::size_t cursor=0;
    auto header=frontend::tokenize(src,1,1,&cursor);
    if(header[0].text!="backend")error(header[0],"se esperaba 'backend'");
    if(header[1].text!="system")error(header[1],"se esperaba 'system'");
    if(header[2].text!=";")error(header[2],"se esperaba ';'");
    std::vector<detail::Chunk> chunks((src.size()+chunk_size-1)/chunk_size);
    parallel::each(chunks.size(),jobs,[&](std::size_t i){
        chunks[i].scan(src,i*chunk_size,std::min(src.size(),(i+1)*chunk_size));
    });
    std::vector<unsigned> starts{0};
    std::vector<Span> spans;
    auto position=[&](std::size_t offset){
        auto p=std::upper_bound(starts.begin(),starts.end(),offset);
        return frontend::Token{"",unsigned(p-starts.begin()),unsigned(offset-*(p-1)+1)};
    };
    bool comment=false;
    unsigned depth=0;
    for(const auto& chunk:chunks){
        starts.insert(starts.end(),chunk.starts.begin(),chunk.starts.end());
        if(comment && chunk.starts.empty())continue;
        auto it=chunk.braces.begin();
        if(comment)it=std::lower_bound(it,chunk.braces.end(),chunk.starts.front());
        comment=chunk.comment;
        for(;it!=chunk.braces.end();++it){
            if(src[*it]=='{'){
                if(depth==0){
                    cursor=detail::skip(src,cursor);
                    const auto p=position(cursor);
                    if(spans.size()>=128)error(p,"más de 128 funciones");
                    spans.push_back({cursor,0,p.line,p.column});
                }
                ++depth;
            } else {
                if(!depth)error(position(*it),"se esperaba 'fn'");
                --depth;
                if(depth==0){
                    cursor=std::size_t(*it)+1;
                    spans.back().end=cursor;
                }
            }
        }
    }
    if(depth)error(position(src.size()),"falta '}'");
    cursor=detail::skip(src,cursor);
    if(cursor!=src.size())error(position(cursor),"se esperaba 'fn'");
    if(spans.empty())error(position(cursor),"se esperaba al menos una función");
    return spans;
}

inline Unit parse_one(const std::string& src,const Span& span) {
    auto text=std::string_view(src).substr(span.start,span.end-span.start);
    return frontend::Parser(text,span.line,span.column).parse_unit();
}

// Even a cached caller must see a changed signature or a new cycle.
template<class Units> inline void validate(const Units& units,const std::vector<Span>& spans) {
    using frontend::error;
    if(units.empty() || units.size()!=spans.size())throw std::runtime_error("índice de funciones inválido");
    std::map<std::string,std::size_t> names;
    std::size_t tokens=3, instructions=0;
    for(std::size_t i=0;i<units.size();++i){
        const auto& u=units[i];
        const frontend::Token decl{u.fn.name,spans[i].line,spans[i].column};
        if(i>=128)error(decl,"más de 128 funciones");
        if(!names.emplace(u.fn.name,i).second)error(decl,"función duplicada '"+u.fn.name+"'");
        if(u.tokens>131072-tokens)error(decl,"demasiados tokens");
        tokens+=u.tokens;
        instructions+=u.fn.code.size();
        if(instructions>32768)error(decl,"más de 32768 instrucciones MXIR en un módulo");
    }
    std::vector<int> depth(units.size());
    auto visit=[&](auto& self,std::size_t i)->int {
        if(depth[i]>0)return depth[i];
        depth[i]=-1;
        int longest=1;
        for(const auto& c:units[i].calls){
            auto t=c.name;
            if(t.line==1)t.column+=spans[i].column-1;
            t.line+=spans[i].line-1;
            auto it=names.find(t.text);
            if(it==names.end())error(t,"función desconocida '"+t.text+"'");
            const auto j=it->second;
            if(c.arity!=units[j].fn.params)error(t,"número incorrecto de argumentos en '"+t.text+"'");
            if(depth[j]==-1)error(t,"llamada recursiva a '"+t.text+"'");
            longest=std::max(longest,1+self(self,j));
            if(longest>32)error(t,"cadena de más de 32 llamadas");
        }
        return depth[i]=longest;
    };
    for(std::size_t i=0;i<units.size();++i)visit(visit,i);
}
} // namespace mx::reader
