#pragma once
#include "projection.hpp"
#include "mundo_x/exact_t_experiment.hpp"
#include <memory>
namespace mxlab {
using Old=mundo_x::ReducedExactTRepresentation;
using C=std::complex<double>;
struct Gate {char op; unsigned a,b=0;};
using Circuit=std::vector<Gate>;
template<class Engine> void apply(Engine& q,Gate g){
 switch(g.op){
 case 'H': q.hadamard(g.a);break;
 case 'T': q.phase_t(g.a);break;
 case 'Z': q.controlled_z(g.a,g.b);break;
 case 'C': q.cnot(g.a,g.b);break;
 default: throw std::invalid_argument("gate");
 }
}
struct Engine {
 using Term=BooleanProjection::Term;
 struct Phase {Term term; unsigned weight;};
 unsigned n;
 std::vector<Phase> phases;
 std::unique_ptr<Old> fallback;
 // Each input is a single bit in its own register. Source 16 is reserved
 // for memory by the original CPU module, so skip that register.
 static Term bit(unsigned i){return Term::input(i+(i>=16));}
 bool compile(const Circuit& c){
  if(n>63 || c.size()<n)return false;
  for(unsigned i=0;i<n;i++)if(c[i].op!='H'||c[i].a!=i)return false;
  for(size_t i=n;i<c.size();i++){
   auto g=c[i];
   if(g.op=='T'){phases.push_back({bit(g.a),1});continue;}
   Term t;
   if(g.op=='Z'){
    if(!Term::compose(t,bit(g.a),bit(g.b),Instruction::And))return false;
    phases.push_back({t,4});
   }else if(g.op=='C' && i+2<c.size() && c[i+1].op=='T' &&
      c[i+1].a==g.b && c[i+2].op=='C' && c[i+2].a==g.a && c[i+2].b==g.b){
    if(!Term::compose(t,bit(g.a),bit(g.b),Instruction::Xor))return false;
    phases.push_back({t,1}); i+=2;
   }else return false;
  }
  return true;
 }
 Engine(unsigned width,const Circuit& c):n(width){
  if(!n)throw std::invalid_argument("width");
  for(auto g:c)if(g.a>=n||((g.op=='C'||g.op=='Z')&&(g.b>=n||g.b==g.a)))
    throw std::invalid_argument("index");
  if(!compile(c)){
   std::vector<Phase>().swap(phases);
   fallback=std::make_unique<Old>(n,65536);
   for(auto g:c)apply(*fallback,g);
  }
 }
 C amplitude(uint64_t x)const{
  if(fallback||x>>n)throw std::logic_error("use reduced engine or check index");
  uint64_t r[64]={};
  for(unsigned i=0;i<n;i++)r[i+(i>=16)]=(x>>i)&1;
  unsigned k=0;
  for(auto& p:phases)k+=p.weight*(p.term.value(r,0)&1);
  return std::polar(std::exp2(-0.5*n),(k&7)*std::acos(-1.)/4);
 }
};
}
