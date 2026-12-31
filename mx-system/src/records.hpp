#pragma once
#include "cache.hpp"
#include "reader.hpp"
#include "optimizer.hpp"

namespace mx::cache {
// Counts and register indices are bounded by MXIR limits before allocation.
// Locations are stored relative to the function, never to a previous file.
inline string pack(const std::vector<reader::Span>& spans){
    Writer w;
    w.num(spans.size());
    for(auto& p:spans){w.num(p.start);w.num(p.end);w.num(p.line);w.num(p.column);}
    return std::move(w.data);
}
inline std::vector<reader::Span> unpack_index(const string& s,const string& src){
    Reader r{s};
    std::vector<reader::Span> out(r.num(128));
    if(out.empty())throw Invalid{};
    std::size_t last=0;
    for(auto& p:out){
        p.start=r.num(src.size());p.end=r.num(src.size());
        p.line=r.num(src.size()+1);p.column=r.num(src.size()+1);
        if(p.start>=p.end || p.start<last || !p.line || !p.column || src[p.end-1]!='}')throw Invalid{};
        last=p.end;
    }
    r.end();
    return out;
}

inline void write_fn(Writer& w,const Function& f,bool positions=true){
    w.text(f.name);w.num(f.params);w.num(f.regs);w.num(f.code.size());
    for(const auto& t:f.code){
        w.text(t.op);w.num(t.dst+1);w.num(t.args.size());
        for(int v:t.args)w.num(v);
        w.num(t.imm);w.num(t.imm>>32);w.text(t.callee);
        if(positions)w.num(t.line);
    }
}
inline Function read_fn(Reader& r){
    Function f;
    f.name=r.text(128);f.params=int(r.num(16));f.regs=int(r.num(2048));
    if(f.name.empty() || f.regs<f.params)throw Invalid{};
    f.code.resize(r.num(8192));
    for(auto& t:f.code){
        t.op=r.text(32);t.dst=int(r.num(f.regs))-1;
        t.args.resize(r.num(16));
        if(!f.regs && !t.args.empty())throw Invalid{};
        for(int& v:t.args)v=int(r.num(f.regs-1));
        t.imm=r.num();t.imm|=U(r.num())<<32;
        t.callee=r.text(128);t.line=int(r.num(1048577));
    }
    return f;
}
inline string pack(const reader::Unit& u){
    Writer w;write_fn(w,u.fn);
    w.num(u.tokens);w.num(u.calls.size());
    for(auto& c:u.calls){
        w.text(c.name.text);w.num(c.name.line);w.num(c.name.column);w.num(c.arity);
    }
    return std::move(w.data);
}
inline reader::Unit unpack_unit(const string& s){
    Reader r{s};
    reader::Unit u;
    u.fn=read_fn(r);u.tokens=r.num(131072);u.calls.resize(r.num(4096));
    for(auto& c:u.calls){
        c.name.text=r.text(128);c.name.line=r.num(1048577);c.name.column=r.num(1048577);
        c.arity=int(r.num(16));
    }
    r.end();return u;
}
struct Optimized { Function fn; opt::Stats stats; };
inline string pack(const Optimized& unit){
    Writer w;write_fn(w,unit.fn);
    auto& s=unit.stats;auto& g=s.graph;
    for(unsigned k:{s.constants,s.reuse,s.permutations,s.background,s.dead,
         g.edges,g.visits,g.joins,g.inlined,g.reductions,g.searches,g.sites,g.fallback,g.budget,g.loops})w.num(k);
    w.num(g.notes.size());
    for(auto& note:g.notes)w.text(note);
    return std::move(w.data);
}
inline Optimized unpack_opt(const string& data){
    Reader r{data};
    Optimized unit;
    unit.fn=read_fn(r);
    auto& s=unit.stats;auto& g=s.graph;
    for(auto p:{&s.constants,&s.reuse,&s.permutations,&s.background,&s.dead,
         &g.edges,&g.visits,&g.joins,&g.inlined,&g.reductions,&g.searches,&g.sites,&g.fallback,&g.budget,&g.loops})*p=r.num();
    g.notes.resize(r.num(16));
    for(auto& note:g.notes)note=r.text(1024);
    r.end();return unit;
}
} // namespace mx::cache
