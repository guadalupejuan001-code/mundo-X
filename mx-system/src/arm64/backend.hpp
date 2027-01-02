#pragma once
#include "../pipeline.hpp"
#include "elf.hpp"
#include "lower.hpp"

namespace mx::a64 {
// Cache relocatable functions, never final addresses. Regrouping, reordering
// and --entry produce fresh symbol indices without invalidating call sites.
inline std::string pack(const Product& unit){
    cache::Writer w;
    w.num(unsigned(unit.route));w.text(unit.symbol.name);
    w.num(unit.symbol.words.size());
    for(Word v:unit.symbol.words)w.num(v);
    w.num(unit.symbol.calls.size());
    for(auto& c:unit.symbol.calls){w.num(c.word);w.text(c.target);}
    return std::move(w.data);
}
inline Product unpack(const std::string& data,const Function& f){
    cache::Reader r{data};
    Product u;
    u.route=Route(r.num(2));
    auto& s=u.symbol;
    s.name=r.text(131);
    if(s.name!="mx_"+f.name)throw cache::Invalid{};
    s.words.resize(r.num(2u<<20));
    if(s.words.empty())throw cache::Invalid{};
    for(auto& w:s.words)w=r.num();
    s.calls.resize(r.num(8192));
    for(auto& c:s.calls){
        c.word=r.num(unsigned(s.words.size()-1));c.target=r.text(131);
        if(s.words[c.word]!=0x94000000u)throw cache::Invalid{};
    }
    r.end();
    return u;
}
inline std::vector<std::uint8_t> assemble(const std::vector<Symbol>& symbols,
        const std::vector<Route>& routes,const pipeline::Trace& stats,
        const pipeline::Options& opt,std::ostream& log){
    auto out=elf(symbols);
    if(opt.trace){
        std::size_t count=0,rels=0;
        for(auto& s:symbols){count+=s.words.size();rels+=s.calls.size();}
        log<<"MX_A64 backend=mx compiled="<<stats.emitted<<" reused="<<stats.emit_hits
           <<" movbe="<<std::count(routes.begin(),routes.end(),Route::movbe)
           <<" affine="<<std::count(routes.begin(),routes.end(),Route::affine)
           <<" general="<<std::count(routes.begin(),routes.end(),Route::general)
           <<" relocations="<<rels<<" words="<<count<<" dotprod="<<opt.dot
           <<" elf_bytes="<<out.size()<<"\n";
    }
    return out;
}

// Standalone clean build. Parse and validate every function before selecting
// the active closure. Fuse optimization and lowering on each worker, keeping
// original bodies immutable whenever cross-function analysis can inspect them.
inline std::vector<std::uint8_t> compile_once(const std::string& src,pipeline::Options opt,
                                               std::ostream& log){
    if(!opt.cache_dir.empty())throw std::logic_error("se esperaba una compilación sin caché");
    if(src.size()<4096)opt.jobs=1;
    pipeline::Trace stats;
    auto in=pipeline::read<pipeline::CleanInputs>(src,opt,cache::Store(""),stats);
    const pipeline::Selection sel(in,opt,stats);
    const auto n=sel.order.size();
    std::vector<const Function*> originals;
    if(stats.edges && !opt.raw && !opt.local)
        for(auto i:sel.order)originals.push_back(&in.units[i].fn);
    const state::Calls calls(originals);
    std::vector<Symbol> symbols(n);
    std::vector<Route> routes(n);
    std::vector<unsigned> loops(n);
    stats.emitters=parallel::each(n,opt.jobs,[&](std::size_t j){
        auto& parsed=in.units[sel.order[j]].fn;
        Function f=originals.empty()?std::move(parsed):Function(parsed);
        if(!opt.raw)loops[j]=mx::optimize_one(f,calls,!opt.local).graph.loops;
        auto product=lower(std::move(f),opt.dot);
        routes[j]=product.route;
        symbols[j]=std::move(product.symbol);
    });
    stats.emitted=unsigned(n);
    if(!opt.raw){stats.optimized=stats.emitted;stats.optimizers=stats.emitters;}
    auto bytes=assemble(symbols,routes,stats,opt,log);
    if(opt.trace){
        stats.print(log,opt);
        log<<"MX_COLD cache=0 session=0 laplace="
           <<std::accumulate(loops.begin(),loops.end(),0u)<<"\n";
    }
    return bytes;
}

inline std::vector<std::uint8_t> object(pipeline::Result& result,const pipeline::Options& opt,
                                        std::ostream& log){
    const cache::Store store(opt.cache_dir);
    const auto& funcs=result.program.funcs;
    std::vector<Symbol> symbols(funcs.size());
    std::vector<Route> routes(funcs.size());
    std::vector<unsigned char> hits(funcs.size());
    auto& stats=result.trace;
    stats.emitters=parallel::each(funcs.size(),opt.jobs,[&](std::size_t i){
        auto& f=funcs[i];
        std::string key,data;
        Product product{};
        if(store.enabled()){
            cache::Writer input;
            cache::write_fn(input,f,false);
            key=(opt.dot?"arm64-sdot-":"arm64-base-")+cache::digest(input.data);
            if(store.get(key,data))try {
                product=unpack(data,f);
                hits[i]=1;
            }catch(const cache::Invalid&){}
        }
        if(!hits[i]){
            product=lower(f,opt.dot);
            if(store.enabled())store.put(key,pack(product));
        }
        symbols[i]=std::move(product.symbol);
        routes[i]=product.route;
    });
    stats.emit_hits=std::accumulate(hits.begin(),hits.end(),0u);
    stats.emitted=unsigned(funcs.size())-stats.emit_hits;
    return assemble(symbols,routes,stats,opt,log);
}
} // namespace mx::a64
