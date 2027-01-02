#pragma once
#include "arm64/backend.hpp"
#include "compiler_io.hpp"
#include <iostream>
#include <memory>
#include <unordered_map>

namespace mx::session {
using std::string;
using Bytes=std::vector<std::uint8_t>;
inline std::string_view view(const Bytes& bytes){
    return {reinterpret_cast<const char*>(bytes.data()),bytes.size()};
}

// A session owns exactly one successful snapshot. Immutable parsed bodies
// and relocatable symbols survive edits and moves, with no on-disk IR reads.
struct Units {
    std::vector<std::shared_ptr<const reader::Unit>> items;
    const reader::Unit& operator[](std::size_t i)const{return *items[i];}
    std::size_t size()const{return items.size();}
    bool empty()const{return items.empty();}
};
struct Snapshot {
    string text;
    std::vector<reader::Span> spans;
    Units units;
    std::vector<string> identities; // Selection uses the change mask in this mode.
    std::vector<std::shared_ptr<const a64::Symbol>> symbols;
    Bytes bytes;
    unsigned selected=0;
    std::string_view body(std::size_t i)const{
        auto& s=spans[i];
        return std::string_view(text).substr(s.start,s.end-s.start);
    }
};

class Compiler {
    const pipeline::Options options;
    Snapshot last;
    void read(Snapshot& next,pipeline::Trace& trace,std::vector<unsigned char>& changed)const try {
        next.spans=reader::index(next.text,next.text.size()<131072?1:options.jobs);
        const auto n=next.spans.size();
        trace.functions=unsigned(n);
        next.units.items.resize(n);
        next.symbols.resize(n);
        changed.resize(n);
        std::unordered_map<std::string_view,std::size_t> previous;
        for(std::size_t i=0;i<last.spans.size();++i)previous.emplace(last.body(i),i);
        std::vector<std::size_t> missing;
        for(std::size_t i=0;i<n;++i){
            const auto it=previous.find(next.body(i));
            if(it==previous.end())missing.push_back(i);
            else{
                next.units.items[i]=last.units.items[it->second];
                next.symbols[i]=last.symbols[it->second];
            }
            changed[i]=!next.symbols[i];
        }
        trace.parsed=unsigned(missing.size());
        trace.read_hits=trace.functions-trace.parsed;
        trace.readers=parallel::each(missing.size(),options.jobs,[&](std::size_t j){
            const auto i=missing[j];
            next.units.items[i]=std::make_shared<reader::Unit>(reader::parse_one(next.text,next.spans[i]));
        });
        // Revalidate all declarations, calls, arities, token and instruction
        // budgets, including units outside an --entry closure.
        reader::validate(next.units,next.spans);
    }catch(const std::runtime_error&){
        (void)mx::parse(next.text);
        throw;
    }

    void regenerate(Snapshot& next,pipeline::Trace& trace)const{
        std::vector<unsigned char> changed;
        read(next,trace,changed);
        const pipeline::Selection selection(next,options,trace,&changed);
        next.selected=trace.selected;
        const auto& order=selection.order;
        std::vector<std::size_t> work;
        std::vector<const Function*> view;
        for(auto i:order){
            if(changed[i])work.push_back(i);
            if(trace.edges && !options.raw && !options.local)view.push_back(&next.units[i].fn);
        }
        if(!work.empty()){
            const state::Calls calls(view);
            trace.emitters=parallel::each(work.size(),options.jobs,[&](std::size_t j){
                const auto i=work[j];
                const auto& original=next.units[i].fn;
                Function fn;
                if(!options.raw){
                    fn=original;
                    mx::optimize_one(fn,calls,!options.local);
                }
                auto code=a64::lower(options.raw?original:fn,options.dot);
                next.symbols[i]=std::make_shared<a64::Symbol>(std::move(code.symbol));
            });
        }
        trace.emitted=unsigned(work.size());
        trace.emit_hits=next.selected-trace.emitted;
        if(!options.raw){
            trace.optimized=trace.emitted;trace.opt_hits=trace.emit_hits;
            trace.optimizers=trace.emitters;
        }
        // Never retain unreachable symbols that could go stale while a
        // former dependency is outside the selected closure.
        if(order.size()!=next.symbols.size()){
            std::vector<bool> keep(next.symbols.size());
            for(auto i:order)keep[i]=true;
            for(std::size_t i=0;i<keep.size();++i)if(!keep[i])next.symbols[i].reset();
        }
        next.bytes=a64::elf_view(order.size(),[&](std::size_t j)->const a64::Symbol& {
            return *next.symbols[order[j]];
        });
    }
public:
    explicit Compiler(const pipeline::Options& o):options(o){}
    void build(const string& src,const string& dest){
        Snapshot candidate;
        candidate.text=files::source(src);
        pipeline::Trace t;
        const bool cold=last.bytes.empty();
        const bool exact=!cold && candidate.text==last.text;
        if(exact){
            t.selected=last.selected;t.functions=unsigned(last.units.size());
            t.read_hits=t.functions;t.emit_hits=t.selected;t.index_hits=1;
            if(!options.raw)t.opt_hits=t.selected;
        }else regenerate(candidate,t);
        const bool written=files::publish(src,dest,view(exact?last.bytes:candidate.bytes));
        if(!exact)last=std::move(candidate);
        if(options.trace)t.print(std::cerr,options);
        std::cout<<"OK kind="<<(exact?"exact":cold?"cold":"edit")
                 <<" parsed="<<t.parsed<<" optimized="<<t.optimized<<" emitted="<<t.emitted
                 <<" selected="<<last.selected<<" bytes="<<last.bytes.size()
                 <<" written="<<written<<std::endl;
    }
};
inline int serve(const string& path,const string& output,const pipeline::Options& opt){
    Compiler compiler(opt);
    string request;
    while(std::getline(std::cin,request)){
        if(!request.empty() && request.back()=='\r')request.pop_back();
        if(request=="quit")break;
        try{
            if(request!="build")throw std::runtime_error("usa build o quit");
            compiler.build(path,output);
        }catch(const std::exception& e){
            std::cerr<<"MX "<<path<<":"<<e.what()<<'\n';
            std::cout<<"ERROR"<<std::endl;
        }
        if(!std::cout)return 1;
    }
    return std::cin.bad()?1:0;
}
} // namespace mx::session
