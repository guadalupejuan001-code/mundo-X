#include "laplace.hpp"
#include <chrono>
#include <iostream>
#include <random>
#include <cstdlib>
#include <cstddef>
using namespace mxlab;
static size_t live=0,peak=0;
struct alignas(std::max_align_t) Header{size_t bytes;};
void* operator new(size_t n){
 if(n>SIZE_MAX-sizeof(Header))throw std::bad_alloc();
 auto p=(Header*)malloc(n+sizeof(Header));if(!p)throw std::bad_alloc();
 p->bytes=n;live+=n;peak=std::max(peak,live);return p+1;
}
void operator delete(void* v)noexcept{
 if(v){auto p=(Header*)v-1;live-=p->bytes;free(p);}
}
void operator delete(void* v,size_t)noexcept{::operator delete(v);}
Circuit make(unsigned n,unsigned seed,bool mixed){
 Circuit c;std::mt19937 rng(seed);
 unsigned m=n/2;
 for(unsigned i=0;i<n;i++)c.push_back({'H',i});
 for(unsigned i=0;i<m;i++)for(unsigned j=i;j<m;j++)
  if(i==j||j==i+1||rng()%2)c.push_back({'Z',i,j+m});
 for(unsigned i=0;i<n;i++)c.push_back({'T',i});
 for(unsigned i=0;i<n;i++)for(unsigned j=i+1;j<n && j/m==i/m;j++){
  if(rng()%2)c.push_back({'Z',i,j});
  if(rng()%3==0)c.insert(c.end(),{{'C',i,j},{'T',j},{'C',i,j}});
 }
 if(mixed)for(unsigned i=0;i<n;i++)c.insert(c.end(),{{'H',i},{'T',i}});
 return c;
}
using Clock=std::chrono::steady_clock;
template<class F>void measure(F f){
 auto base=live; peak=base;auto t=Clock::now();
 auto q=f();auto e=Clock::now();auto mem=peak-base;
 std::cout<<','<<std::chrono::duration<double,std::micro>(e-t).count()<<','<<mem;
 if constexpr(std::is_same_v<decltype(q),Old>)std::cout<<','<<q.component_count();
 else std::cout<<','<<q.phases.size();
}
double fidelity(const std::vector<C>& a,const std::vector<C>& b){
 C s{};double x=0,y=0;
 for(size_t i=0;i<a.size();i++){s+=conj(a[i])*b.at(i);x+=norm(a[i]);y+=norm(b[i]);}
 auto f=norm(s)/(x*y);
 if(!(fabs(x-1)<1e-8&&fabs(y-1)<1e-8&&fabs(f-1)<1e-9))throw std::runtime_error("validation");
 return f;
}
int main(){
 std::cout<<"n,seed,mixed,gates,old_us,old_peak_B,components,new_us,new_peak_B,terms,F_old,F_new\n";
 for(bool mixed:{false,true})for(unsigned n:{8,10,12,14,16})for(unsigned seed=1;seed<=5;seed++){
  if(mixed&&n>12)continue;
  auto c=make(n,seed,mixed);
  auto old=[&]{Old q(n,65536);for(auto g:c)apply(q,g);return q;};
  auto fresh=[&]{return Engine(n,c);};
  std::cout<<n<<','<<seed<<','<<mixed<<','<<c.size();
  measure(old);measure(fresh);
  auto q=fresh();if(bool(q.fallback)!=mixed)throw std::runtime_error("dispatch");
  mundo_x::DenseCore64 d(n);for(auto g:c)apply(d,g);
  std::vector<C> v;
  if(mixed)v=q.fallback->dense_from_reduced();
  else for(size_t i=0;i<d.state().size();i++)v.push_back(q.amplitude(i));
  std::cout<<std::setprecision(16);
  if(n<=12)std::cout<<','<<fidelity(old().dense_from_reduced(),d.state());
  else std::cout<<",NA";
  std::cout<<','<<fidelity(v,d.state())<<std::setprecision(7)<<std::endl;
 }
}
