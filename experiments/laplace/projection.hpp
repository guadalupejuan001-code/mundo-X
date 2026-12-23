#pragma once
#include <cstdint>
#include <initializer_list>
namespace mxlab {
struct Instruction {enum Kind {And,Or,Xor};};
// Included inside cosmic_pc::ether_arm64, after the portable decoder.
// Algebraic normal form for the final values of a whole straight-line
// block. A word is k XOR (a & X) XOR (b & Y) XOR (c & X & Y).
// The two variables are arbitrary 64-bit sources, optionally realigned.
// The expression does not grow when more instructions are composed.
struct BooleanProjection {
  using U=std::uint64_t;
  using I=Instruction;
  static constexpr unsigned memory_id=16, none=0xffff;
  struct Term {
    U k=0,a=0,b=0,c=0;
    unsigned x=none,y=none;
    static Term input(unsigned i) noexcept {return {0,~U(0),0,0,i*64,none};}
    void normalize() noexcept {
      if(!(b|c))y=none;
      if(!(a|c)){x=y;a=b;b=0;y=none;}
    }
    void narrow(U mask) noexcept {
      k&=mask;a&=mask;b&=mask;c&=mask;normalize();
    }
    static U source(unsigned id,const U* r,U m) noexcept {
      const auto n=id&63;
      U u=id/64==memory_id?m:r[id/64];
      return n?(u<<n)|(u>>(64-n)):u;
    }
    U value(const U* r,U m) const noexcept {
      if(x==none)return k;
      const U l=source(x,r,m);
      if(y==none)return k^(a&l);
      const U h=source(y,r,m);
      return k^(a&l)^(b&h)^(c&l&h);
    }
    void shift(bool left,unsigned n) noexcept {
      if(!n)return;
      for(auto p:{&a,&b,&c,&k})*p=left?*p<<n:*p>>n;
      for(auto p:{&x,&y})if(*p!=none)*p=(*p&~63u)|((*p+(left?n:64-n))&63);
      normalize();
    }
    // Four evaluations at compile time determine the exact truth table
    // separately at every bit position, including constants and aliases.
    static bool compose(Term& out,Term l,Term h,I::Kind op) noexcept {
      unsigned s=none,t=none;
      for(unsigned id:{l.x,l.y,h.x,h.y})if(id!=none && id!=s && id!=t) {
        if(s==none)s=id;else if(t==none)t=id;else return false;
      }
      auto point=[&](const Term& q,U x,U y){
        U p=q.x==s?x:y,r=q.y==s?x:y;
        return q.k^(q.a&p)^(q.b&r)^(q.c&p&r);
      };
      auto eval=[&](U x,U y) {
        const U u=point(l,x,y),v=point(h,x,y);
        return op==I::And?(u&v):op==I::Or?(u|v):(u^v);
      };
      U z=eval(0,0),x=eval(~U(0),0)^z,y=eval(0,~U(0))^z;
      out={z,x,y,eval(~U(0),~U(0))^z^x^y,s,t};
      out.normalize();
      return true;
    }
  };
};
}
