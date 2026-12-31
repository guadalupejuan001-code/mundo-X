#include "reader.hpp"
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace mx::reader;
using std::string;
constexpr unsigned seed=31032026;
const string header="backend system;";
const string main_body="fn main()->u64{return foo(3);}";
const string foo="fn foo(x:u64)->u64{if x {return x/2;}else{return 0;}}";
unsigned valid=0, rejected=0;

void require(bool ok,const string& detail) {
    if(!ok)throw std::runtime_error(detail);
}
std::vector<Unit> read(const string& src,const std::vector<Span>& spans,unsigned jobs){
    std::vector<Unit> units(spans.size());
    mx::parallel::each(spans.size(),jobs,[&](std::size_t i){units[i]=parse_one(src,spans[i]);});
    validate(units,spans);
    return units;
}
void compare(const string& src,unsigned jobs=4) {
    const auto baseline=mx::parse(src);
    const auto spans=mx::reader::index(src,jobs);
    require(baseline.funcs.size()==spans.size(),"function count");
    const auto units=read(src,spans,jobs);
    std::size_t total=3;
    for(std::size_t i=0;i<spans.size();++i){
        const auto& s=spans[i];
        require(src.compare(s.start,2,"fn")==0 && src.at(s.end-1)=='}',"region");
        const auto& a=baseline.funcs[i];
        const auto& b=units[i].fn;
        total+=units[i].tokens;
        require(a.name==b.name && a.params==b.params && a.regs==b.regs &&
                a.code.size()==b.code.size(),"function shape");
        for(std::size_t j=0;j<a.code.size();++j){
            auto& x=a.code[j];auto& y=b.code[j];
            require(x.op==y.op && x.dst==y.dst && x.args==y.args && x.imm==y.imm &&
                    x.callee==y.callee && x.line==y.line+int(s.line)-1,"MXIR or line");
        }
    }
    require(total+1==mx::frontend::tokenize(src).size(),"token count");
    ++valid;
}

template<class F> string fail(F f){
    try{f();}catch(const std::runtime_error& e){return e.what();}
    throw std::runtime_error("accepted invalid source");
}
void invalid(const string& src,bool exact=true){
    string ref=fail([&]{mx::parse(src);});
    const auto run=[&](unsigned n){return fail([&]{read(src,mx::reader::index(src,n),n);});};
    string result=run(4);
    require(result==run(1),"job count changed diagnostic");
    if(exact)require(ref==result,"diagnostic "+ref+" vs "+result);
    ++rejected;
}

void boundaries(){
    compare(header+main_body+foo,1);
    compare("# {\r\nbackend // ;\rsystem# }\n; "+main_body+"\r\n"+foo+"/// {\r#}");
    const std::size_t k=chunk_size;
    for(int shift=-3;shift<=3;shift++){
        string h=header+main_body;
        h.resize(k+shift,' ');
        compare(h+"// } {{ fn ghost \r\n"+foo);
        compare(h+"# } {{"+string(3*k,'}')+"\r"+foo);
        compare(h+foo+"// {{");
        compare(h+"\r\n"+foo+"# }}");
        compare(h+"fn foo(x:u64)->u64{\r\n // }\n return x/2;}");
        invalid(h+"// {\r\nfn foo(x:u64)->u64 {\r  return @;}");
    }
    string body=header+main_body+"fn foo(x:u64)->u64{";
    body.resize(k-1,' ');
    compare(body+"//{ }\nreturn x;}");
    compare(header+main_body+foo+string(1024*1024-header.size()-main_body.size()-foo.size(),' '));
    invalid(string(1024*1024+1,' '));
    std::mt19937 rng(seed);
    for(int t=0;t<160;t++){
        string src=header;
        for(unsigned j=0;j<5;j++){
            src+=string(rng()%(k/2),' ');
            src+=(rng()&1)?"#":"//";
            src+=string(rng()%k,(rng()&1)?'{':'}');
            src+=rng()%3==0?"\n":(rng()&1)?"\r\n":"\r";
            src+="fn f"+std::to_string(j)+"(x:u64)->u64{ # }\n if x { return x; } return 0; }";
        }
        compare(src,t%4+1);
    }
}
void edits(){
    auto old=header+main_body+foo;
    auto units=read(old,mx::reader::index(old,3),3);
    for(const auto& prefix:{"    ","\n\n\t","// }\r\n","#\r \r\n"}){
        string moved=header+prefix+main_body+"fn foo()->u64{return 0;}";
        auto spans=mx::reader::index(moved,2);
        units[1]=parse_one(moved,spans[1]);
        auto from_cache=fail([&]{validate(units,spans);});
        require(from_cache==fail([&]{mx::parse(moved);}),"stale caller location");
        invalid(moved);
    }
    invalid(header+main_body);
    invalid(header+foo+foo,false);
    invalid(header+main_body+"fn foo(x:u64)->u64{return main();}");
    invalid(header+"fn a()->u64{\r\n\treturn missing();}");
    invalid(header+"fn a()->u64{\r\n\treturn missing_variable;}");
    invalid(header+"fn a()->u64{return 5; // }");
    invalid(header+"fn a()->u64{return 5;} }",false);
    invalid(header+foo+"/* unavailable */",false);
    invalid(header+"fn a()->u64{return 1 || 0;}");
    invalid(header+"fn a()->u64{return 0;}"+string(1,'\0'),false);
    invalid("");invalid("backend");invalid("backend sys");invalid(header);
}
void limits(){
    string src=header;
    for(int i=0;i<128;i++)src+="fn x"+std::to_string(i)+"()->u64{return 0;}";
    compare(src);
    invalid(src+"fn one_more()->u64{return 0;}");
    string chain=header;
    for(int i=0;i<32;i++)chain+="fn f"+std::to_string(i)+"()->u64{return f"+std::to_string(i+1)+"();}";
    invalid(chain+"fn f32()->u64{return 0;}");
    string a=header,b=header;
    for(int i=0;i<9;i++){
        auto begin="fn z"+std::to_string(i)+"()->u64{var x=0;";
        b+=begin;
        for(int j=0;j<2046;j++)b+="if x{}";
        b+="return x;}";
        if(i<8){
            a+=begin;
            for(int j=0;j<4092;j++)a+="x=x;";
            a+="return x;}";
        }
    }
    invalid(b,false);
    invalid(a,false);
    a.erase(a.find("x=x;"),4);
    compare(a);
}
}
int main()try{
    boundaries();edits();limits();
    std::cout<<"MX_READER_PASS seed="<<seed<<" valid="<<valid<<" rejected="<<rejected<<"\n";
}catch(const std::exception& e){
    std::cerr<<"MX_READER_FAIL "<<e.what()<<"\n";
    return 1;
}
