#define MUNDO_X_PC_STATE_RAM 1
#include "../x86_cpu.hpp"

#include <iostream>
#include <map>
#include <random>
#include <sstream>
#include <tuple>

namespace {
using namespace cosmic_pc;
using Status = DiagnosticReadStatus;
using Page = std::array<std::uint8_t,4096>;
unsigned checks = 0;
void need(bool ok, const char* message) { ++checks; if (!ok) throw std::runtime_error(message); }
Page varied(unsigned seed) {
  std::mt19937 rng(seed); Page p;
  for (auto& b : p) b = std::uint8_t(rng());
  return p;
}
template<class Ram> auto metrics(const Ram& ram) {
  const auto m = ram.metrics();
  return std::make_tuple(m.logical_bytes,m.allocated_bytes,m.metadata_bytes,m.allocated_pages,
      m.pattern_pages,m.spilled_pages,m.backing_reads,m.backing_writes,m.backing_cache_hits,
      m.backing_cache_bytes,m.backing_clean_pages,m.backing_clean_reclaims);
}
auto connector_metrics(const EtherStateRam& ram) {
  const auto c = ram.connector_reads();
  return std::make_tuple(c.seed,c.literal,c.cache_hits,c.shared_hits,c.decodes,c.indexed,c.field,
      c.materialized_bytes,c.elapsed_ns);
}

void rules_dense_and_seeded() {
  for (unsigned mode=0;mode<3;++mode) {
    EtherStateRam ram(64ULL<<30,1<<20);
    if (mode==0) ram.configure_qram_packed();
    else ram.configure_seeded_field(0xfedcba9876543210ULL,4096,mode==2);
    Page expected{},actual{};
    ram.read_block(0x200000,expected.data(),4096);
    const auto before=metrics(ram);
    need(ram.diagnostic_peek_block(0x200000,actual.data(),4096)==Status::Ok && actual==expected,
         "implicit seeded/zero read changed bytes");
    need(before==metrics(ram),"implicit read allocated or changed metrics");
    ram.write_byte(0x200011,0x73);
    ram.read_block(0x200000,expected.data(),4096);
    need(ram.diagnostic_peek_block(0x200000,actual.data(),4096)==Status::Ok && actual==expected,
         "sparse patches reconstructed incorrectly");
    const auto dense=varied(17+mode);
    ram.write_block(0x201000,dense.data(),dense.size());
    need(ram.diagnostic_peek_block(0x201000,actual.data(),4096)==Status::Ok && actual==dense,
         "dense or coefficient basis read incorrect");
    std::array<std::uint8_t,44> cross{},gold;
    ram.read_block(0x200ff0,gold.data(),gold.size());
    const auto stable=metrics(ram);
    need(ram.diagnostic_peek_block(0x200ff0,cross.data(),cross.size())==Status::Ok && cross==gold,
         "cross-page physical read incorrect");
    need(metrics(ram)==stable,"cross-page read changed RAM state");
    const std::uint8_t last=0x99; ram.write_block((64ULL<<30)-1,&last,1);
    need(ram.diagnostic_peek_block((64ULL<<30)-1,actual.data(),1)==Status::Ok && actual[0]==last,
         "64 GiB upper bound read failed");
    actual.fill(0xa5); const auto sentinel=actual;
    need(ram.diagnostic_peek_block((64ULL<<30)-1,actual.data(),2)==Status::InvalidRange && actual==sentinel,
         "overflow changed destination");
    need(ram.diagnostic_peek_block(0,actual.data(),4097)==Status::InvalidRange && actual==sentinel,
         "unbounded diagnostic read accepted");
  }
  SparseRam fallback(3*4096,3*4096); Page dense=varied(77),actual{};
  fallback.write_block(4096,dense.data(),dense.size());
  need(fallback.diagnostic_peek_block(4096,actual.data(),actual.size())==Status::Ok && actual==dense,
       "non-state-RAM compatibility read failed");
}

bool fail_decode=false;
int encode_runs(const char* in,char* out,int size,int cap) {
  int used=0;
  for(int i=0;i<size;) { int n=1; while(i+n<size && n<255 && in[i+n]==in[i])++n;
    if(used+2>cap)return 0;
    out[used++]=char(n);out[used++]=in[i];i+=n; }
  return used;
}
int decode_runs(const char* in,char* out,int size,int cap) {
  if(fail_decode)return -1;
  int used=0;if(size%2)return -1;
  for(int i=0;i<size;i+=2){const int n=static_cast<unsigned char>(in[i]);if(used+n>cap)return -1;
    std::memset(out+used,in[i+1],n);used+=n;}return used;
}
void immutable_connectors() {
  EtherStateRam ram(8*4096,8*4096);ram.configure_seeded_field(17,8*4096);
  Page expected,actual;
  for(std::size_t i=0;i<expected.size();++i)expected[i]=std::uint8_t(i/16);
  ram.write_block(4096,expected.data(),expected.size());
  auto converted=ram.translate_connector_pages({encode_runs,decode_runs},8,0,
      EtherStateRam::ReclaimClock::time_point::max());
  need(converted.translated==1,"compressed connector fixture not created");
  ram.observe_connector_reads(true);const auto before=connector_metrics(ram);const auto m=metrics(ram);
  need(ram.diagnostic_peek_block(4096,actual.data(),actual.size())==Status::Ok && actual==expected,
       "local compressed fragment decode failed");
  need(before==connector_metrics(ram) && m==metrics(ram),"peek changed connector metrics/cache accounting");
  actual.fill(0x8c);const auto unchanged=actual;fail_decode=true;
  need(ram.diagnostic_peek_block(4096,actual.data(),actual.size())==Status::DecodeFailed && actual==unchanged,
       "decode failure exposed partial bytes");
  fail_decode=false;
  EtherStateRam fields(8*4096,8*4096);fields.configure_seeded_field(57,fields.size(),true);
  auto random=varied(5909);std::copy_n(random.begin(),1024,expected.begin());
  for(std::size_t word=128;word<expected.size()/8;++word){std::fill_n(expected.begin()+8*word,8,0);expected[8*word]=std::uint8_t(1+word%15);}
  fields.write_block(4096,expected.data(),expected.size());
  need(fields.connector_pages()==1,"field connector fixture not created");
  fields.observe_connector_reads(true);const auto f=connector_metrics(fields);
  need(fields.diagnostic_peek_block(4096,actual.data(),actual.size())==Status::Ok && actual==expected,
       "field connector materialization incorrect");
  need(f==connector_metrics(fields),"field connector peek was accounted as guest activity");
}

struct Backing final:EtherStateRam::PageBacking {
  std::map<std::uint64_t,Page> data;unsigned reads=0,writes=0;
  void read(std::uint64_t p,std::uint8_t* b)override{++reads;std::memcpy(b,data.at(p).data(),4096);}
  void write(std::uint64_t p,const std::uint8_t* b)override{++writes;std::memcpy(data[p].data(),b,4096);}
  void reset()noexcept override{data.clear();}
};
void no_backing_io() {
  EtherStateRam ram(4*4096,4096);auto backing=std::make_unique<Backing>();auto* host=backing.get();
  ram.attach_page_backing(std::move(backing));auto expected=varied(33),other=varied(34);Page actual;
  ram.write_block(0,expected.data(),4096);ram.write_block(4096,other.data(),4096);
  need(ram.spilled_pages()>0,"backing fixture did not spill");
  actual.fill(0xc4);const auto unchanged=actual;const auto before=metrics(ram);
  need(ram.diagnostic_peek_block(0,actual.data(),4096)==Status::BackingUnavailable && actual==unchanged,
       "uncached backing was observed");
  need(!host->reads && metrics(ram)==before,"diagnostic invoked backing I/O");
  ram.read_block(0,actual.data(),4096);const auto cached=metrics(ram);const auto reads=host->reads;
  need(ram.diagnostic_peek_block(0,actual.data(),4096)==Status::Ok && actual==expected,
       "already cached backing unreadable");
  need(reads==host->reads && cached==metrics(ram),"cached backing peek touched LRU metrics");
}

void media_peek() {
  for(unsigned mode=0;mode<3;++mode){
    EtherStateRam ram(4*4096,4*4096);ram.configure_qram_packed();auto source=varied(51);Page actual;
    unsigned ordinary_reads=0,debug_reads=0;bool fail=false;
    EtherStateRam::MediaRead debug;
    if(mode)debug=[&](auto at,auto* into,auto n){++debug_reads;if(fail)throw std::runtime_error("identity changed");
      std::memcpy(into,source.data()+at,n);return true;};
    need(ram.attach_readonly_media(source.size(),[&](auto at,auto* into,auto n){++ordinary_reads;
      std::memcpy(into,source.data()+at,n);return true;},debug),"media attach");
    ram.write_block(4096,source.data(),source.size());
    need(ram.reference_media_transfer(4096,0,source.data(),source.size())==1,"media fixture reference");
    auto window=ram.media_read_window();actual.fill(0x4a);const auto sentinel=actual;
    const auto stable=metrics(ram);auto status=ram.diagnostic_peek_block(4096,actual.data(),4096);
    need(mode ? status==Status::Ok && actual==source : status==Status::MediaUnavailable && actual==sentinel,
         "cold media peek policy");
    need(!ordinary_reads && metrics(ram)==stable,"diagnostic invoked ordinary media/counters");
    if(mode){fail=true;actual.fill(0x4a);
      need(ram.diagnostic_peek_block(4096,actual.data(),4096)==Status::MediaUnavailable && actual==sentinel,
           "changed media source exposed partial data");fail=false;}
    ram.read_block(4096,actual.data(),4096);const auto calls=ordinary_reads,debug_calls=debug_reads;
    need(ram.diagnostic_peek_block(4096,actual.data(),4096)==Status::Ok && actual==source,
         "cached media read incorrect");
    need(calls==ordinary_reads && debug_calls==debug_reads,"cached media peek made I/O");
  }
}

struct BoundByte final:EtherStateRam::QuantumAuthority {
  mutable unsigned reads=0;
  bool contains(std::uint64_t a)const noexcept override{return a==4096;}
  std::vector<std::uint64_t> bound_addresses(std::uint64_t a,std::size_t n)const override{
    return a<=4096 && n>4096-a ? std::vector<std::uint64_t>{4096}:std::vector<std::uint64_t>{};}
  std::uint8_t read(std::uint64_t)const override{++reads;throw std::runtime_error("must not observe");}
  void write(const std::vector<std::pair<std::uint64_t,std::uint8_t>>&)override{throw std::runtime_error("must not store");}
  std::uint64_t revision()const noexcept override{return 5;}
  std::size_t state_bytes()const noexcept override{return 8;}
  void reset()noexcept override{}
};
void cpu_isolation() {
  Cpu cpu(4<<20);cpu.a20_enabled=true;cpu.cr2=0xfeed;cpu.cr3=0x1ad000;
  std::array<std::uint8_t,44> output;output.fill(0xe1);const auto sentinel=output;
  unsigned device_reads=0,device_writes=0;
  cpu.mmio_claim_hook=[](auto){return true;};cpu.mmio_range_claim_hook=[](auto a,auto n){return a<0x2000 && a+n>0x1000;};
  cpu.mmio_read_hook=[&](auto)->std::optional<std::uint8_t>{++device_reads;return 0;};
  cpu.mmio_write_hook=[&](auto,auto){++device_writes;return true;};
  need(cpu.diagnostic_read_physical(0x1000,output.data(),44)==Status::DeviceOrUnverified && output==sentinel,
       "MMIO leaked into diagnostic");
  need(!device_reads && !device_writes,"device callback invoked");
  cpu.mmio_range_claim_hook={};
  need(cpu.diagnostic_read_physical(0,output.data(),44)==Status::DeviceOrUnverified,"unverified map accepted");
  cpu.mmio_range_claim_hook=[](auto,auto)->bool{throw std::runtime_error("map failed");};
  need(cpu.diagnostic_read_physical(0,output.data(),44)==Status::DeviceOrUnverified,"map exception escaped");
  cpu.mmio_claim_hook={};cpu.mmio_range_claim_hook={};
  unsigned window_reads=0;
  cpu.memory.attach_window(0x3000,4096,[&](auto){++window_reads;return 0;},[](auto,auto){});
  need(cpu.diagnostic_read_physical(0x3000,output.data(),44)==Status::DeviceOrUnverified && !window_reads,
       "memory window callback invoked");
  auto quantum=std::make_shared<BoundByte>();cpu.memory.attach_quantum_authority(quantum);
  need(cpu.diagnostic_read_physical(4080,output.data(),44)==Status::QuantumBound && !quantum->reads,
       "quantum bound byte observed");
  BootTiming timing;BootScalarTiming scalar(timing);cpu.memory.set_boot_scalar_timing(&scalar);
  const auto times=timing.counters().times;const auto before=metrics(cpu.memory);
  need(cpu.diagnostic_read_physical(0x8000,output.data(),44)==Status::Ok,"plain RAM rejected");
  need(times==timing.counters().times && before==metrics(cpu.memory),"timers/metrics changed");
  need(cpu.cr2==0xfeed && cpu.cr3==0x1ad000 && !cpu.fault && !cpu.instructions && !cpu.page_walks && !cpu.page_translation_hits,
       "CPU architecture or execution accounting changed");
  cpu.a20_enabled=false;cpu.memory.write_byte(0,0x37);
  need(cpu.diagnostic_read_physical(0x100000,output.data(),1)==Status::Ok && output[0]==0x37,"A20 alias ignored");
  need(cpu.diagnostic_read_physical(0xffff0,output.data(),44)==Status::InvalidRange,"A20 wrap accepted as contiguous");
}
void delivered_exception_observation() {
  Cpu cpu(2<<20);cpu.regs[Cpu::ESP]=0x7000;
  cpu.memory[0x7c00]=0x0f;cpu.memory[0x7c01]=0x0b; // UD2 -> #UD
  cpu.write16(6*4,0x2000);cpu.write16(6*4+2,0);
  need(cpu.step()==StepResult::Executed && !cpu.fault && cpu.eip==0x2000 &&
       cpu.diagnostic_exception_deliveries()==1 && cpu.diagnostic_last_exception_vector()==6,
       "delivered exception observation did not record a successful #UD");
  std::uint8_t byte=0;
  need(cpu.diagnostic_read_physical(0x2000,&byte,1)==Status::Ok &&
       cpu.diagnostic_exception_deliveries()==1 && cpu.diagnostic_last_exception_vector()==6,
       "diagnostic read changed exception observation");
  cpu.reset();
  need(cpu.diagnostic_exception_deliveries()==0 && cpu.diagnostic_last_exception_vector()==-1,
       "CPU reset retained stale exception observation");
}
}

int main(){try{rules_dense_and_seeded();immutable_connectors();no_backing_io();media_peek();cpu_isolation();delivered_exception_observation();
  std::cout<<"{\"suite\":\"diagnostic_memory\",\"checks\":"<<checks<<",\"status\":\"PASS\"}\n";
  return 0;}catch(const std::exception& e){std::cerr<<"FAIL after "<<checks<<" checks: "<<e.what()<<'\n';return 1;}}
