#include "composer.hpp"
#include "laplace/algebra.hpp"
#include "parser.hpp"
#include "interpreter.hpp"
#include "optimizer.hpp"
#include <iostream>
#include <random>
#include <stdexcept>

using mx::U;
using mx::Program;

static void check(bool condition, const std::string& msg) {
    if (!condition) throw std::runtime_error("Laplace: " + msg);
}

static Program parse(const std::string& body) {
    return mx::parse("backend system; fn run(n:u64,s:u64,m:u64,k:u64)->u64 {" +
                     body + "} fn twice(x:u64)->u64 { return x*2; }");
}

static Program composed(Program p, unsigned expected=1) {
    auto& f=p.funcs[0];
    check(mx::laplace::compose(f)==expected,"número de bucles");
    check(mx::laplace::compose(f)==0,"segunda pasada");
    return p;
}

static U run(const Program& p, const std::vector<U>& args, U budget=100000, U expected_err=0) {
    U err=0;
    std::vector<std::uint8_t> mem(16);
    const U result=mx::interpret(p,"run",args,mem,err,budget);
    check(err==expected_err,"error de ejecución " + std::to_string(err));
    return result;
}

static void straight(const Program& p) {
    for (const auto& t:p.funcs[0].code) check(t.op!="jmp","queda una vuelta");
}

static void scalar_laws() {
    constexpr U max=~U(0);
    std::mt19937_64 rng(58107);
    auto compare=[&](U a,U b,U n) {
        auto matrix=mundo_x::laplace::Affine::identity(1);
        matrix.at(0,0)=a;
        matrix.at(0,1)=b;
        const auto reference=matrix.power(n);
        auto [m,k]=mx::laplace::detail::scalar_power(a,b,n);
        check(m==reference.at(0,0) && k==reference.at(0,1),"coeficientes de Laplace");
        if (n<=256) {
            const U initial=rng();
            U x=initial;
            for (U i=0;i<n;i++) x=a*x+b;
            check(x==m*initial+k,"ley escalar frente a iteración");
        }
    };
    for (U a:{U(0),U(1),U(2),U(3),max})
        for (U b:{U(0),U(1),max})
            for (U n:{U(0),U(1),U(2),U(256),U(1)<<63,max})
                compare(a,b,n);
    for (unsigned i=0;i<2048;i++) {
        const U a=rng(), b=rng(), n=rng();
        compare(a,b,i%2?n:n%257);
    }
}

// Contrastar la composición directa con la iteración literal, incluyendo
// límites invertidos, pasos descendentes, desbordes y contador observable.
static unsigned literal_loops() {
    std::mt19937_64 rng(93123);
    unsigned count=0;
    for (const char* expression:{"x","0","1","x+1","3*x+7","-x","x-x",
                                 "3*(x-7)-x","x*18446744073709551615+3"}) {
        for (const bool up:{false,true}) for (const bool left:{false,true}) {
            for (const U initial:{0,7,17}) {
                std::string condition=left?"i":"7";
                condition+=left==up?"<":">";
                condition+=left?"7":"i";
                const auto raw=parse("var x=s; var i="+std::to_string(initial)+"; while "+
                    condition+" { x="+expression+"; "+(up?"i=1+i;":"i=i-1;")+" } return x+i;");
                const auto& f=raw.funcs.front();
                std::size_t head=0,back=0;
                for (std::size_t j=0;j<f.code.size();++j) {
                    if(f.code[j].op=="label" && !head)head=j;
                    if(f.code[j].op=="jmp")back=j;
                }
                check(head && back>head && mx::laplace::detail::literal_loop(f,head,head+3,back),
                      "ruta directa de Laplace");
                const auto direct=composed(raw);
                straight(direct);
                for (unsigned rep=0;rep<8;++rep) {
                    const std::vector<U> args{0,rng(),0,0};
                    check(run(direct,args,64)==run(raw,args),"ley literal y contador");
                    ++count;
                }
            }
        }
    }
    // Una unión puede cambiar el valor inicial. Un acceso a memoria o la
    // división por cero conserva sus efectos y no entra en la ley directa.
    auto branch=parse("var x=s; var i=0; if n { i=5; } while i<7 { x=x*3+1; i=i+1; } return x+i;");
    auto dynamic=composed(branch);
    for (U n:{0,1})check(run(branch,{n,9,0,0})==run(dynamic,{n,9,0,0}),"entrada condicional");
    for (const std::string expr:{"x*i","x*x","x/0","load8(x)","twice(x)"})
        composed(parse("var x=s; var i=0; while i<7 { x="+expr+"; i=i+1; } return x;"),0);
    return count;
}

int main() {
    constexpr U max=~U(0);
    scalar_laws();
    const auto literals=literal_loops();
    std::mt19937_64 rng(29017);
    const auto raw=parse("var i=0; var x=s; while i<n { x=x*m+k; i=i+1; } return x;");
    const auto fast=composed(raw);
    auto opt=fast;
    mx::optimize(opt);

    // Contrastar el bucle original, su composición y la optimización posterior.
    for (unsigned rep=0; rep<1000; ++rep) {
        const U n=rng()%251, s=rng(), m=rng(), k=rng();
        const std::vector<U> args{n,s,m,k};
        U x=s;
        for (U i=0; i<n; ++i) x=x*m+k;
        check(run(raw,args)==x && run(fast,args,2000)==x && run(opt,args,2000)==x,
              "recurrencia dinámica");
    }
    const Program* variants[]={&fast,&opt};
    for (const auto* p:variants) {
        check(run(*p,{max,9,1,31},2000)==9+max*31,"contador u64 máximo");
        check(run(*p,{max,9,0,31},2000)==31,"mapa constante");
        check(run(*p,{max,9,max,31},2000)==22,"involución impar");
        check(run(*p,{max-1,9,max,31},2000)==9,"involución par");
        check(run(*p,{max,9,2,31},2000)==U(0)-31,"punto fijo");
        check(run(*p,{0,max,0,31},2000)==max,"estado inicial");
    }

    // Las potencias con coeficientes conocidos se resuelven al compilar.
    const auto known=composed(parse("var i=0; var x=s; while i<18446744073709551615 {"
                                    "x=2*x+7; i=i+1; } return x;"));
    straight(known);
    check(run(known,{0,51,0,0},64)==U(0)-7,"potencia en compilación");
    const auto literal=parse("let a=3; var i=7; var x=s; while i<103 {"
                             "x=x*a+7; i=i+1; } return x+i;");
    const auto evaluated=composed(literal);
    straight(evaluated);
    for (unsigned i=0; i<48; i++) {
        const std::vector<U> args{0,rng(),0,0};
        check(run(literal,args)==run(evaluated,args,64),"potencia literal");
    }
    const auto sum=composed(parse("var i=0; var x=s; while n>i { x=k+x; i=1+i; } return x;"));
    straight(sum);
    check(run(sum,{max,53,0,29},64)==53+max*29,"traslación");
    const auto replace=composed(parse("var i=n; var x=s; while i { x=k; i=i-1; } return x;"));
    straight(replace);
    check(run(replace,{0,7,3,4},64)==7 && run(replace,{max,7,3,4},64)==4,"reemplazo");

    unsigned comparisons=0;
    const std::pair<unsigned,std::string> cases[]={
        {1,"var i=n; var x=s; while i!=0 { x=x*m+k; i=i-1; } return x+i;"},
        {1,"var i=n; var x=s; while i>17 { i=i-1; x=k-m*x; } return x+i;"},
        {1,"var i=n; var x=s; while 8<i { x=x+x; x=x*m-k; i=i-1; } return x-i;"},
        {1,"var i=9; var x=s; while i<n { let t=x+k; x=-t*m+x; i=i+1; } return x+i;"},
        {1,"var i=0; var x=s; while i<n { let y=x; x=k; x=x+y*m; i=i+1; } return x+i;"},
        {1,"var i=7; if m { i=22; } var x=s; while i<19 { x=x*3+7; i=i+1; } return x-i;"},
        {2,"var i=0; var x=s; while i<n { x=x*3+k; i=i+1; } "
           "while i { x=x*m+1; i=i-1; } return x+i;"},
        {3,"var i=0; var x=s; while i<3 { x=x+0; x=x+0; x=x+0; i=i+1; } "
           "while i<n { x=x*m+k; i=i+1; } while i { x=x+k; i=i-1; } return x+i;"}
    };
    for (const auto& [hits,body]:cases) {
        const auto before=parse(body);
        const auto p=composed(before,hits);
        auto after=p;
        mx::optimize(after);
        for (unsigned rep=0; rep<128; ++rep) {
            const std::vector<U> args{rep,rng(),rep%2?rng():0,rng()};
            const auto expected=run(before,args);
            check(run(p,args)==expected && run(after,args)==expected,body);
            ++comparisons;
        }
    }

    // Conservar estados intermedios observables, excepciones y variantes sin prueba.
    for (const std::string body:{
        "x=x+i;", "x=x*x;", "x=x/0;", "x=x%k;", "x=twice(x);", "x=load8(i);",
        "x=x+1; store8(i,x);", "if x { x=x+1; }", "x=x+1; i=i+1;",
        "x=x+1; last=x;", "x=x+1; last=last-1;", "x=x+1; let t=i;"
    }) {
        composed(parse("var x=s; var i=0; var last=n; while i<last {" + body +
                       " i=i+1; } return x+last;"),0);
    }
    for (const std::string body:{
        "while i<=n { x=x+1; i=i+1; }", "while i<n { x=x+1; i=i-1; }",
        "while i<n { x=x+1; i=i+2; }", "while i<x { x=x+1; i=i+1; }",
        "while i<load8(n) { x=x+1; i=i+1; }", "while i!=n { x=x+1; i=i+1; }"
    }) composed(parse("var i=0; var x=s;" + body + "return x;"),0);
    const auto trap=composed(parse("var i=0; var x=s; while i<n { x=x/k; i=i+1; } return x;"),0);
    check(run(trap,{0,29,3,0})==29 && run(trap,{1,29,3,0},100,2)==0,"división por cero");
    const auto observe=composed(parse("var i=0; var x=s; while i<n { x=x+k; store8(i,x); i=i+1; }"
                                      "return load8(1);"),0);
    check(run(observe,{8,11,3,7})==25 && run(observe,{17,11,3,7},500,1)==0,"memoria");

    // Sin espacio para nuevos registros o instrucciones se conserva el original.
    auto full=raw;
    full.funcs[0].regs=1024;
    auto& code=full.funcs[0].code;
    const auto original=code.size();
    check(!mx::laplace::compose(full.funcs[0]) && code.size()==original,"tope de registros");
    full.funcs[0].regs=raw.funcs[0].regs;
    code.insert(code.begin(),4096-original,mx::Inst{"nop",-1,{},0,{},1});
    check(!mx::laplace::compose(full.funcs[0]) && code.size()==4096,"tope de instrucciones");
    check(run(full,{2,1,3,2})==17,"ejecución sin transformación");
    std::cout<<"MX_COMPOSER_PASS differential="<<(1000+48+comparisons+literals)<<" literal="<<literals<<"\n";
}
