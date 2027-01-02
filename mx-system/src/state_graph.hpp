#pragma once
#include "ir.hpp"
#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <tuple>
#include <utility>

namespace mx::state {

struct Report {
    unsigned edges=0, visits=0, joins=0, inlined=0, reductions=0, searches=0;
    unsigned sites=0, fallback=0, budget=0, loops=0;
    std::vector<std::string> notes;
};
inline bool store(const Inst& t) { return t.op.compare(0,5,"store")==0; }
inline int bytes(const Inst& t) { return std::stoi(t.op.substr(5))/8; }
inline bool writes(const Inst& t) { return store(t) || t.op=="copy" || t.op=="fill8"; }
inline bool query(const Inst& t) { return t.op=="find8" || t.op=="dot_i8"; }

// Acyclic call graph. Unknown callees and any possible write invalidate the
// last region, unless a short body is exposed directly in the caller.
struct Calls {
    std::map<std::string,const Function*> names;
    std::set<std::string> dirty;
    // The functions must remain alive and immutable while this summary is used.
    explicit Calls(const std::vector<const Function*>& view) { build(view); }
    explicit Calls(const Program& p) {
        std::vector<const Function*> view;
        view.reserve(p.funcs.size());
        for(const auto& f:p.funcs)view.push_back(&f);
        build(view);
    }
private:
    void build(const std::vector<const Function*>& view) {
        for(auto f:view)names[f->name]=f;
        // Scan each body once. A write or unknown call is a seed. Only its
        // callers need to be reconsidered, even for reverse declaration order.
        std::map<const Function*,std::vector<const Function*>> callers;
        std::vector<const Function*> pending;
        auto mark=[&](const Function* f){
            if(dirty.insert(f->name).second)pending.push_back(f);
        };
        for(auto f:view){
            for(const auto& t:f->code){
                if(writes(t)){mark(f);break;}
                if(t.op!="call")continue;
                auto target=names.find(t.callee);
                if(target==names.end()){mark(f);break;}
                callers[target->second].push_back(f);
            }
        }
        for(std::size_t k=0;k<pending.size();++k){
            auto it=callers.find(pending[k]);
            if(it!=callers.end())for(auto f:it->second)mark(f);
        }
    }
public:
    bool changes(const std::string& name) const { return !names.count(name) || dirty.count(name); }
    void expose(Function& f,Report& stat) const {
        // Only inline leaf functions without branches. Registers are fresh per
        // call. The evaluation order and all memory/trap instructions survive.
        if(!std::any_of(f.code.begin(),f.code.end(),[](const Inst& t){
            return t.op=="fill8" || query(t) || t.op=="call";
        })) return;
        std::vector<Inst> out;
        unsigned added=0;
        for(const auto& c:f.code){
            if(c.op!="call" || !names.count(c.callee)){out.push_back(c);continue;}
            auto& g=*names.at(c.callee);
            if(g.code.empty() || g.code.back().op!="ret" || g.code.size()>24 ||
               added+g.code.size()>256 || f.regs+g.regs>1024 ||
               !std::any_of(g.code.begin(),g.code.end(),[](const Inst& t){return writes(t)||query(t);}) ||
               std::any_of(g.code.begin(),g.code.end()-1,[](const Inst& t){
                   return t.op=="call" || t.op=="label" || t.op=="jmp" || t.op=="jz" || t.op=="ret";
               })){
                out.push_back(c);continue;
            }
            const int start=f.regs;
            auto mapreg=[&](int i){return i<g.params?c.args.at(i):start+i-g.params;};
            for(auto t:g.code){
                for(int& r:t.args) r=mapreg(r);
                if(t.dst>=0) t.dst=mapreg(t.dst);
                if(t.op=="ret"){t.op="mov";t.dst=c.dst;}
                t.line=c.line;
                out.push_back(t);
            }
            f.regs+=g.regs-g.params;
            added+=unsigned(g.code.size());++stat.inlined;
        }
        f.code=std::move(out);
    }
};

// A value number is an equality proof, never an alias guess. We number only
// immutable inputs, constants, size and expressions built solely out of them.
// Multiple assignments and loop-varying temporaries get no number.
inline std::vector<int> number(const Function& f) {
    std::vector<int> defs(f.regs), id(f.regs,-1);
    int next=0;
    for(int i=0;i<f.params;i++){++defs[i];id[i]=next++;}
    for(auto& t:f.code) if(t.dst>=0) ++defs.at(t.dst);
    std::map<std::tuple<std::string,U,std::vector<int>>,int> table;
    for(auto& t:f.code){
        if(t.dst<0 || defs[t.dst]!=1 || t.op=="call" || query(t) ||
           t.op.compare(0,4,"load")==0) continue;
        std::vector<int> v=t.args;
        for(int& x:v) x=id.at(x);
        if(std::find(v.begin(),v.end(),-1)!=v.end())continue;
        if(t.op=="mov"){id[t.dst]=v.at(0); continue;}
        auto r=table.emplace(std::make_tuple(t.op,t.imm,v),next);
        if(r.second)++next;
        id[t.dst]=r.first->second;
    }
    return id;
}

// Meet on all incoming paths. Coverage is a must fact, writes and origins
// are may sets. An incompatible join loses precision, never memory effects.
struct Fact {
    int base=-1, len=-1;
    std::set<int> seeds, stores;
    bool repeated=false;
    bool valid() const {return base>=0 && len>=0;}
    bool operator==(const Fact& x) const {
        return base==x.base && len==x.len && seeds==x.seeds && stores==x.stores && repeated==x.repeated;
    }
    void bound(){
        if(stores.size()>16 || seeds.size()>16) *this=Fact{};
    }
    void join(const Fact& x){
        if(!valid() || base!=x.base || len!=x.len){*this=Fact{};return;}
        seeds.insert(x.seeds.begin(),x.seeds.end());
        stores.insert(x.stores.begin(),x.stores.end());
        repeated|=x.repeated;
        bound();
    }
};
struct Graph {
    const Function& f;
    const Calls& calls;
    std::vector<int> id;
    std::vector<Fact> before;
    std::vector<std::vector<int>> edges;
    bool converged=true;
    Graph(const Function& fn,const Calls& c,Report& r): f(fn),calls(c),id(number(fn)),
        before(f.code.size()),edges(f.code.size()){
        const int n=int(f.code.size());
        if(!n)return;
        std::map<U,int> labels;
        std::vector<unsigned> fanin(n);
        for(int i=0;i<n;i++) if(f.code[i].op=="label")labels[f.code[i].imm]=i;
        for(int i=0;i<n;i++){
            auto& t=f.code[i];
            if(t.op=="jmp" || t.op=="jz")edges[i].push_back(labels.at(t.imm));
            if(t.op!="ret" && t.op!="jmp" && i+1<n)edges[i].push_back(i+1);
            for(int j:edges[i]){++r.edges; ++fanin[j];}
        }
        for(unsigned k:fanin) if(k>=2)++r.joins;
        std::vector<bool> seen(n),pending(n);
        seen[0]=pending[0]=true;
        std::deque<int> work{0};
        int budget=n*48+64;
        while(!work.empty()){
            if(--budget<0){converged=false; ++r.budget;return;}
            int i=work.front();work.pop_front();pending[i]=false;++r.visits;
            auto out=before[i];
            const auto& t=f.code[i];
            if(t.op=="fill8"){
                out=Fact{};
                if(id[t.args[0]]>=0 && id[t.args[1]]>=0){
                    out.base=id[t.args[0]];out.len=id[t.args[1]];out.seeds.insert(i);
                }
            } else if(t.op=="copy" || (t.op=="call" && calls.changes(t.callee)))out=Fact{};
            else if(store(t) && out.valid()){
                if(!out.stores.insert(i).second)out.repeated=true;
                out.bound();
            }
            for(int j:edges[i]){
                auto merged=out;
                if(seen[j]){
                    merged.join(before[j]);
                    if(merged==before[j])continue;
                }
                before[j]=std::move(merged);seen[j]=true;
                if(!pending[j]){pending[j]=true;work.push_back(j);}
            }
        }
    }
    bool matches(int i) const {
        auto& t=f.code[i];auto& v=before[i];
        if(!v.valid() || !query(t) || id[t.args[0]]!=v.base)return false;
        if(t.op=="dot_i8")return id[t.args[1]]==v.base && id[t.args[2]]==v.len;
        return id[t.args[1]]==v.len && !v.repeated;
    }
};

struct Plan {
    std::set<int> seeds, steps;
    bool covers(int i) const {return seeds.count(i) || steps.count(i);}
    void add(const Fact& fact){
        seeds.insert(fact.seeds.begin(),fact.seeds.end());
        steps.insert(fact.stores.begin(),fact.stores.end());
    }
};

// Emit ordinary, checked MXIR. No VM-side magic or unchecked memory access.
// Both the reference engine and the native backend consume the same plan.
class Lower {
    const Function& f;
    const Graph& g;
    Plan energy,search;
    std::set<int> replace;
    std::map<int,std::vector<int>> slot;
    Function result;
    int line=0,base=-1,len=-1,background=-1,sum=-1;
    U label=0;
    struct Limit {};
    int fresh(){
        if(result.regs>=2048)throw Limit{};
        return result.regs++;
    }
    void put(std::string op,int dst,std::vector<int> args={},U imm=0){
        if(result.code.size()>=8192)throw Limit{};
        result.code.push_back({std::move(op),dst,std::move(args),imm,{},line});
    }
    int value(const std::string& op,std::vector<int> args,U imm=0){
        int r=fresh();put(op,r,std::move(args),imm);return r;
    }
    int literal(U n){return value("const",{},n);}
    void set(int r,int a){put("mov",r,{a});}
    U skip(int cond){U l=label++;put("jz",-1,{cond},l);return l;}
    void end(U l){put("label",-1,{},l);}
    int add_byte(int a,int j){return j?value("+",{a,literal(j)}):a;}
    void seed(int i,const Inst& t){
        set(base,t.args[0]);set(len,t.args[1]);set(background,t.args[2]);
        if(energy.seeds.count(i))put("uniform_dot",sum,{background,len});
        if(search.seeds.count(i) && !slot.empty()){
            int inactive=literal(~U(0));
            for(auto& e:slot) for(int r:e.second)set(r,inactive);
        }
    }
    void change(int i,const Inst& t){
        bool dot=energy.steps.count(i),find=search.steps.count(i);
        if(!dot && !find)return;
        for(int j=0;j<bytes(t);++j){
            int addr=add_byte(t.args[0],j);
            int rel=value("-",{addr,base});
            if(find)set(slot.at(i).at(j),rel);
            if(!dot)continue;
            // Unsigned subtraction handles stores on either side of a valid
            // span. The original store still checks its full width and traps.
            U done=skip(value("<",{rel,len}));
            int old=g.before[i].stores.empty()?background:value("load8",{addr});
            int cur=j?value(">>",{t.args[1],literal(8*j)}):t.args[1];
            int one=literal(1);
            int prev=value("uniform_dot",{old,one});
            int now=value("uniform_dot",{cur,one});
            int delta=value("-",{now,prev});
            put("+",sum,{sum,delta});
            end(done);
        }
    }
    void find(int i,const Inst& t){
        const auto& e=g.before[i].stores;
        if(e.empty()){put("uniform_find",t.dst,{background,len,t.args[2]});return;}
        // If k addresses were touched, the first untouched byte, if present,
        // is among offsets 0..k. Mark at most 16 offsets in a single word.
        // Probe the FINAL values, so repeated/overlapping stores are harmless.
        int mask=fresh(),best=fresh();
        put("const",mask);set(best,len);
        int needle=value("&",{t.args[2],literal(255)});
        int width=literal(64);
        for(int site:e)for(int pos:slot.at(site)){
            U done=skip(value("<",{pos,len}));
            int flag=value("<<",{value("<",{pos,width}),pos});
            put("|",mask,{mask,flag});
            int observed=value("load8",{value("+",{base,pos})});
            int match=value("==",{observed,needle});
            U next=skip(value("&",{match,value("<",{pos,best})}));
            set(best,pos);end(next);end(done);
        }
        int hole=value("ctz",{value("~",{mask})});
        int bg=value("&",{background,literal(255)});
        U done=skip(value("&",{value("==",{needle,bg}),value("<",{hole,best})}));
        set(best,hole);end(done);set(t.dst,best);
    }
public:
    Lower(const Function& fn,const Graph& graph): f(fn),g(graph),result{f.name,f.params,f.regs,{}} {}
    bool run(Function& dst,Report& r) try {
        unsigned dots=0,finds=0;
        for(int i=0;i<int(f.code.size());++i){
            const Inst& t=f.code[i];
            if(t.op=="label")label=std::max(label,t.imm+1);
            if(!query(t))continue;
            if(!g.matches(i)){++r.fallback;continue;}
            const Fact& fact=g.before[i];
            unsigned width=0;
            for(int j:fact.stores) width+=bytes(f.code[j]);
            if(width>16){++r.fallback;continue;}
            if(t.op=="dot_i8"){energy.add(fact);++dots;}
            else{search.add(fact);++finds;}
            replace.insert(i);
        }
        if(replace.empty())return false;
        base=fresh();len=fresh();background=fresh();sum=fresh();
        for(int i:search.steps)for(int j=0;j<bytes(f.code[i]);++j)slot[i].push_back(fresh());
        for(int i=0;i<int(f.code.size());++i){
            auto& t=f.code[i];line=t.line;
            if(replace.count(i)){
                if(t.op=="dot_i8")set(t.dst,sum);else find(i,t);
                continue;
            }
            if(store(t))change(i,t);
            if(result.code.size()>=8192)throw Limit{};
            result.code.push_back(t);
            if(energy.seeds.count(i)||search.seeds.count(i))seed(i,t);
        }
        r.reductions+=dots;r.searches+=finds;
        std::set<int> changed=energy.steps;
        changed.insert(search.steps.begin(),search.steps.end());
        r.sites+=unsigned(changed.size());
        r.notes.push_back(f.name+" dot="+std::to_string(dots)+" find="+std::to_string(finds)+
            " store_sites="+std::to_string(changed.size()));
        dst=std::move(result);
        return true;
    } catch(const Limit&){++r.budget;return false;}
};
inline void apply(Function& f,const Calls& calls,Report& stat){
    if(!std::any_of(f.code.begin(),f.code.end(),query))return;
    Graph graph(f,calls,stat);
    if(graph.converged)Lower(f,graph).run(f,stat);
}
} // namespace mx::state
