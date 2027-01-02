#pragma once
#include "llvm.hpp"
#include "parallel.hpp"
#include "records.hpp"
#include <fstream>
#include <numeric>
#include <mutex>
#include <type_traits>
#include <ostream>
#include <set>

namespace mx::pipeline {
using std::string;
struct Options {
    unsigned jobs=std::max(1u,std::min(4u,std::thread::hardware_concurrency()));
    bool raw=false,local=false,dot=false,trace=false;
    string entry,cache_dir,parts;
};
struct Trace {
    unsigned functions=0, selected=0, edges=0, index_hits=0, chunks=0;
    unsigned readers=0, optimizers=0, emitters=0;
    unsigned parsed=0, read_hits=0, optimized=0, opt_hits=0, emitted=0, emit_hits=0;
    void print(std::ostream& out,const Options& o) const {
        out<<"MX_PIPE jobs="<<o.jobs<<" functions="<<functions<<" selected="<<selected
           <<" edges="<<edges<<" chunks="<<chunks<<" index_hits="<<index_hits
           <<" read_workers="<<readers<<" opt_workers="<<optimizers<<" emit_workers="<<emitters
           <<" parsed="<<parsed<<" read_hits="<<read_hits<<" optimized="<<optimized
           <<" opt_hits="<<opt_hits<<" emitted="<<emitted<<" emit_hits="<<emit_hits<<'\n';
    }
};
struct Result {
    Program program;
    opt::Stats stats;
    Trace trace;
    string llvm;
};

inline std::vector<reader::Span> locate(const string& src,const Options& o,
                                        const cache::Store& store,Trace& t){
    string key,data;
    if(store.enabled()){
        key="index-"+cache::digest(src);
        if(store.get(key,data))try {
            auto v=cache::unpack_index(data,src);
            ++t.index_hits;
            return v;
        } catch(const cache::Invalid&){}
    }
    auto v=reader::index(src,src.size()<131072?1:o.jobs);
    t.chunks=unsigned((src.size()+reader::chunk_size-1)/reader::chunk_size);
    if(store.enabled())store.put(key,cache::pack(v));
    return v;
}

struct CleanInputs {
    std::vector<reader::Span> spans;
    std::vector<reader::Unit> units;
};
struct Inputs : CleanInputs { std::vector<string> identities; };
template<class Input=Inputs>
inline Input read(const string& src,const Options& o,const cache::Store& store,Trace& t) try {
    Input in;
    constexpr bool disk=std::is_same_v<Input,Inputs>;
    if constexpr(disk)in.spans=locate(src,o,store,t);
    else{
        in.spans=reader::index(src,src.size()<131072?1:o.jobs);
        t.chunks=unsigned((src.size()+reader::chunk_size-1)/reader::chunk_size);
    }
    const auto n=in.spans.size();
    t.functions=unsigned(n);
    in.units.resize(n);
    if constexpr(disk)in.identities.resize(n);
    std::vector<unsigned char> hits(n);
    t.readers=parallel::each(n,o.jobs,[&](std::size_t i){
        const auto& p=in.spans[i];
        string key,data;
        if constexpr(disk)if(store.enabled()){
            auto source=std::string_view(src).substr(p.start,p.end-p.start);
            in.identities[i]=cache::digest(source);
            key="read-"+in.identities[i];
            if(store.get(key,data))try {
                in.units[i]=cache::unpack_unit(data);
                hits[i]=1;return;
            }catch(const cache::Invalid&){}
        }
        in.units[i]=reader::parse_one(src,p);
        if constexpr(disk)if(store.enabled())store.put(key,cache::pack(in.units[i]));
    });
    t.read_hits=std::accumulate(hits.begin(),hits.end(),0u);
    t.parsed=t.functions-t.read_hits;
    reader::validate(in.units,in.spans);
    return in;
} catch(const std::runtime_error&){
    // Preserve the original parser's diagnostic precedence and exact locations
    // for malformed modules, including multiple errors in different regions.
    (void)mx::parse(src);
    throw;
}

// The input DAG was validated for all functions, including inactive ones.
// A transitive callee edit can change the write summary seen by an ancestor.
// Hash dependencies once in postorder. Emit only the requested closure.
struct Selection {
    std::vector<std::size_t> order;
    std::vector<string> revisions;
    // The same validated closure drives disk keys and in-memory invalidation.
    // With an edit mask, propagate only along actual edges, in postorder.
    template<class Input>
    Selection(const Input& in,const Options& o,Trace& t,
              std::vector<unsigned char>* changed=nullptr) {
        const auto n=in.units.size();
        std::map<string,std::size_t> index;
        for(std::size_t i=0;i<n;++i)index.emplace(in.units[i].fn.name,i);
        revisions.resize(n);
        std::vector<bool> active(n);
        auto visit=[&](auto& self,std::size_t i)->void {
            if(active[i])return;
            active[i]=true;
            string material;
            if constexpr(std::is_same_v<Input,Inputs>)material=in.identities[i];
            std::set<std::size_t> seen;
            for(auto& c:in.units[i].calls){
                auto j=index.at(c.name.text);
                if(!seen.insert(j).second)continue;
                ++t.edges;
                self(self,j);
                if(changed){
                    if(!o.raw && !o.local)(*changed)[i]|=(*changed)[j];
                }else if constexpr(std::is_same_v<Input,Inputs>)material+=revisions[j];
            }
            if constexpr(std::is_same_v<Input,Inputs>){
                if(!material.empty())revisions[i]=cache::digest(material);
            }
        };
        if(o.entry.empty()){
            for(std::size_t i=0;i<n;++i)visit(visit,i);
        }else{
            auto it=index.find(o.entry);
            if(it==index.end())throw std::runtime_error("función desconocida '"+o.entry+"'");
            visit(visit,it->second);
        }
        for(std::size_t i=0;i<n;++i)if(active[i])order.push_back(i);
        t.selected=unsigned(order.size());
    }
};

inline void transform(Inputs& in,const Selection& sel,const Options& o,const cache::Store& store,
                      Result& result,bool optimize){
    auto& t=result.trace;
    Program original;
    for(auto i:sel.order)original.funcs.push_back(std::move(in.units[i].fn));
    if(!optimize || o.raw)result.program=std::move(original);
    else{
        std::once_flag init;
        std::optional<state::Calls> calls;
        const auto n=sel.order.size();
        std::vector<cache::Optimized> out(n);
        std::vector<unsigned char> hits(n);
        t.optimizers=parallel::each(n,o.jobs,[&](std::size_t j){
            const auto i=sel.order[j];
            string data,key;
            if(store.enabled()){
                key=o.local?"local-"+in.identities[i]:"global-"+sel.revisions[i];
                if(store.get(key,data))try {
                    out[j]=cache::unpack_opt(data);
                    hits[j]=1;return;
                }catch(const cache::Invalid&){}
            }
            std::call_once(init,[&]{
                if(o.local || !t.edges)calls.emplace(std::vector<const Function*>{});
                else calls.emplace(original);
            });
            out[j].fn=original.funcs[j];
            out[j].stats=mx::optimize_one(out[j].fn,*calls,!o.local);
            if(store.enabled())store.put(key,cache::pack(out[j]));
        });
        t.opt_hits=std::accumulate(hits.begin(),hits.end(),0u);
        t.optimized=t.selected-t.opt_hits;
        for(auto& u:out){
            merge_stats(result.stats,u.stats);
            result.program.funcs.push_back(std::move(u.fn));
        }
    }
    for(std::size_t j=0;j<sel.order.size();++j){
        int offset=int(in.spans[sel.order[j]].line)-1;
        if(offset)for(auto& inst:result.program.funcs[j].code)inst.line+=offset;
    }
}

// The key depends on the effective IR and target lowering, not the source
// position, worker count or the method that produced those instructions.
inline void emit(const Options& o,const cache::Store& store,Result& result){
    auto& t=result.trace;
    const auto& p=result.program;
    const auto n=p.funcs.size();
    std::vector<string> bodies(n);
    std::vector<unsigned char> hits(n);
    if(!o.parts.empty() && !std::filesystem::create_directory(o.parts))
        throw std::runtime_error("el directorio de fragmentos ya existe");
    t.emitters=parallel::each(n,o.jobs,[&](std::size_t i){
        const auto& fn=p.funcs[i];
        auto& body=bodies[i];
        string key;
        if(store.enabled()){
            cache::Writer w;
            cache::write_fn(w,fn,false);
            key=(o.dot?"sdot-":"llvm-")+cache::digest(w.data);
            hits[i]=store.get(key,body);
        }
        if(!hits[i]){
            body=llvm_detail::Emitter{}.body(fn,o.dot);
            if(store.enabled())store.put(key,body);
        }
        if(!o.parts.empty()){
            auto name=std::to_string(1000+i).substr(1)+".ll";
            std::ofstream file(std::filesystem::path(o.parts)/name,std::ios::binary);
            file<<llvm_detail::shard(fn,body,o.dot);
            file.close();
            if(!file)throw std::runtime_error("no se pudo emitir "+name);
        }
    });
    t.emit_hits=std::accumulate(hits.begin(),hits.end(),0u);
    t.emitted=t.selected-t.emit_hits;
    if(o.parts.empty())result.llvm=llvm_detail::assemble(p,bodies,o.dot);
}

inline Result build(const string& src,const Options& o,const string& mode){
    const cache::Store store(o.cache_dir);
    Result result;
    auto in=read(src,o,store,result.trace);
    const Selection selection(in,o,result.trace);
    transform(in,selection,o,store,result,mode!="header" && mode!="check");
    if(mode=="llvm")emit(o,store,result);
    return result;
}
} // namespace mx::pipeline
