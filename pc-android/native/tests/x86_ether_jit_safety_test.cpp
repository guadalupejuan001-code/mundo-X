#include <pc_machine.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

// Runs against the candidate or the unmodified baseline selected by -I.
// ETHER_JIT_BASELINE suppresses only new-feature assertions, never state checks.
namespace {
using cosmic_pc::Cpu;
using cosmic_pc::PcMachine;
using cosmic_pc::StepResult;
namespace arm64 = cosmic_pc::ether_arm64;
constexpr std::uint64_t entry = 0xa000, stack = 0x19000;
constexpr std::array<std::uint64_t, 4> heads{0xa000,0xb000,0xe000,0xf000};
unsigned checks = 0, differential_cases = 0;
void check(bool value, const std::string& context) {
  ++checks;
  if (!value) throw std::runtime_error(context);
}
void boot(PcMachine& m, bool translated) {
  m.boot_long_mode_demo();
  m.run(4000);
  check(m.cpu.is_long_mode() && m.cpu.halted && !m.cpu.fault, "boot fixture");
  m.cpu.halted = false;
  m.cpu.eip = entry;
  m.cpu.regs[Cpu::ESP] = stack;
  m.cpu.enable_page_translation_cache();
  m.cpu.enable_ether_arm64_blocks(translated);
  m.enable_boot_acceleration();
}
void put(Cpu& c, std::uint64_t at, const std::vector<std::uint8_t>& bytes) {
  c.memory.write_block(at,bytes.data(),bytes.size());
}
void reset_state(Cpu& c, std::uint64_t ip=entry, std::uint64_t value=0,
                 std::uint32_t flags=2|Cpu::IF|Cpu::DF|Cpu::AF|Cpu::CF|Cpu::OF) {
  for (unsigned r=0;r<16;++r) c.regs[r]=0xfedcba9876543200ULL+r;
  c.regs[Cpu::ESP]=stack;
  c.regs[Cpu::EAX]=c.regs[Cpu::R9]=value;
  c.regs[Cpu::ECX]=0x1122334455667788ULL;
  c.eip=ip;c.eflags=flags;c.halted=false;
}
void same(const Cpu& a,const Cpu& b,const std::string& name) {
  if (a.regs!=b.regs || a.eip!=b.eip || a.eflags!=b.eflags || a.halted!=b.halted || a.fault || b.fault) {
    std::cerr<<"case="<<name<<" rip "<<std::hex<<a.eip<<"/"<<b.eip
             <<" flags "<<a.eflags<<"/"<<b.eflags<<std::dec<<"\n";
    for(unsigned i=0;i<16;++i) if(a.regs[i]!=b.regs[i])
      std::cerr<<"reg="<<i<<" "<<std::hex<<a.regs[i]<<"/"<<b.regs[i]<<std::dec<<"\n";
    check(false,"architectural mismatch: "+name);
  }
  ++checks;
}
void scalar_steps(Cpu& c,unsigned steps,const std::string& name) {
  for(unsigned i=0;i<steps;++i) check(c.step()==StepResult::Executed,"scalar fault: "+name);
}
unsigned warm(Cpu& c,unsigned budget) {
  const auto ip=c.eip;
  for(unsigned i=0;i<6;++i) {
    c.eip=ip;
    const auto regs=c.regs;const auto flags=c.eflags;const auto before=c.instructions;
    auto n=c.try_ether_arm64_block(budget);
    if(n) {check(n<=budget,"native exceeded grant");return n;}
    check(c.eip==ip && c.regs==regs && c.eflags==flags && c.instructions==before,
          "zero-step fallback mutated architectural state");
  }
  throw std::runtime_error("native block never compiled");
}
void append_imm(std::vector<std::uint8_t>& p,std::uint64_t value,unsigned width) {
  for(unsigned i=0;i<width;++i)p.push_back(std::uint8_t(value>>(8*i)));
}
std::vector<std::uint8_t> branch_program(bool test,unsigned width,unsigned cc,bool near,std::uint32_t imm=1) {
  std::vector<std::uint8_t> p;
  if(width==2)p.push_back(0x66);
  if(test) {
    p.push_back(width==8?0x4d:0x45); // R9, R9; byte R9B is unambiguous with REX.
    p.push_back(width==1?0x84:0x85);p.push_back(0xc9);
  } else {
    if(width==8)p.push_back(0x48);
    p.push_back(width==1?0x80:0x81);p.push_back(0xf8);
    append_imm(p,imm,width==8?4:width);
  }
  if(near) {p.push_back(0x0f);p.push_back(0x80|cc);append_imm(p,16,4);}
  else {p.push_back(0x70|cc);p.push_back(16);}
  return p;
}
void flag_readers_and_fusions() {
  PcMachine native,scalar;boot(native,true);boot(scalar,false);
  constexpr std::array<std::uint64_t,12> values{0,1,3,0x7f,0x80,0xff,0x100,0x7fff,
    0x8000,0x80000000ULL,0x8000000000000000ULL,UINT64_MAX};
  const std::array<std::vector<std::uint8_t>,4> readers{{
    {0x9f},                       // LAHF must see PF/AF/ZF/SF/CF from TEST/CMP.
    {0x9c,0x58},                  // PUSHFQ; POP RAX must see the complete image.
    {0x83,0xd2,0x00},             // ADC EDX,0 consumes the exact carry.
    {0x41,0x0f,0x92,0xc2}         // SETB R10B consumes the exact carry.
  }};
  for(bool test:{true,false}) for(unsigned width:{1U,2U,4U,8U})
    for(unsigned cc=0;cc<16;++cc) {
      if(test && cc!=4 && cc!=5)continue;
      for(bool near:{false,true}) for(std::uint32_t imm:{0U,1U,127U,255U,4095U,0x80000000U,0xffffffffU}) {
        if(test && imm!=0)continue;
        const auto branch=branch_program(test,width,cc,near,imm);
        for(unsigned reader=0;reader<readers.size();++reader) {
          std::vector<std::uint8_t> program(64,0xf4);
          std::copy(branch.begin(),branch.end(),program.begin());
          for(auto at:{branch.size(),branch.size()+16})
            std::copy(readers[reader].begin(),readers[reader].end(),program.begin()+at);
          for(auto* c:{&native.cpu,&scalar.cpu})put(*c,entry,program);
          for(auto value:values) {
            for(auto* c:{&native.cpu,&scalar.cpu})reset_state(*c,entry,value);
            const auto name=std::string(test?"TEST":"CMP")+"/w"+std::to_string(width)+"/cc"+
              std::to_string(cc)+"/imm"+std::to_string(imm)+"/reader"+std::to_string(reader);
            const auto retired=warm(native.cpu,2);check(retired==2,"two-instruction grant");
            scalar_steps(scalar.cpu,retired,name);same(native.cpu,scalar.cpu,name);
            scalar_steps(native.cpu,reader==1?2:1,name+" reader native");
            scalar_steps(scalar.cpu,reader==1?2:1,name+" reader scalar");
            same(native.cpu,scalar.cpu,name+" flags reader");
            if(reader==1)check(native.cpu.read64(stack-8)==scalar.cpu.read64(stack-8),"PUSHFQ image");
            ++differential_cases;
          }
        }
      }
    }
#ifndef ETHER_JIT_BASELINE
  check(native.cpu.ether_arm64_stats().fused_test_branches>0,"no TEST fusion retired");
  check(native.cpu.ether_arm64_stats().fused_compare_branches>0,"no CMP fusion retired");
#endif
  std::cout<<"JIT_FLAG_READERS_PASS cases="<<differential_cases<<"\n";
}
std::vector<std::uint8_t> jump(std::uint64_t at,std::uint64_t target,std::vector<std::uint8_t> prefix,
                               unsigned cc=16) {
  if(cc<16) {prefix.push_back(0x0f);prefix.push_back(0x80|cc);}
  else prefix.push_back(0xe9);
  append_imm(prefix,std::uint32_t(target-(at+prefix.size()+4)),4);
  return prefix;
}
void install_chain(Cpu& c) {
  put(c,heads[0],jump(heads[0],heads[1],{0x83,0xc0,1})); // ADD EAX,1.
  put(c,heads[1],jump(heads[1],heads[2],{0x85,0xc0},5)); // TEST EAX,EAX; JNZ.
  put(c,heads[2],jump(heads[2],heads[3],{0x83,0xe8,1})); // SUB EAX,1.
  put(c,heads[3],jump(heads[3],heads[0],{0xff,0xc3}));   // INC EBX preserves CF.
}
void warm_chain(Cpu& c) {
  for(auto at:heads){reset_state(c,at,7);check(warm(c,2)==2,"warm chain block");}
}
void chain_and_budget() {
  PcMachine native,scalar;boot(native,true);boot(scalar,false);
  install_chain(native.cpu);install_chain(scalar.cpu);warm_chain(native.cpu);
#ifndef ETHER_JIT_BASELINE
  check(native.cpu.ether_arm64_virtual_stats().translated_block_capacity>=32768,"cache below 32768");
  const auto links=native.cpu.ether_arm64_stats().chain_links;
#endif
  for(bool bus:{false,true})for(unsigned budget:{1U,2U,3U,7U,16U,63U,64U}) {
    for(auto* c:{&native.cpu,&scalar.cpu})reset_state(*c,entry,7);
    std::mutex mutex;std::unique_lock<std::mutex> lock(mutex);
    auto retired=native.cpu.try_ether_arm64_block(budget,bus?&lock:nullptr);
    check(retired==(budget/2)*2,"chain returned wrong bounded retirement");
    check(lock.owns_lock(),"chain lost bus ownership");
    scalar_steps(scalar.cpu,retired,"chain budget");same(native.cpu,scalar.cpu,"chain budget");
  }
#ifndef ETHER_JIT_BASELINE
  check(native.cpu.ether_arm64_stats().chain_links>links,"warm cache blocks were never directly chained");
  check(native.cpu.ether_arm64_stats().lazy_flags_overwritten>0,"no deferred flags eliminated");
#endif
  // Mutate a target on a different guest page after links have warmed.
  for(auto* c:{&native.cpu,&scalar.cpu}) {
    put(*c,heads[1],jump(heads[1],heads[2],{0x31,0xc0},4)); // XOR EAX,EAX; JZ.
    reset_state(*c,entry,7);
  }
  const auto retired=native.cpu.try_ether_arm64_block(64);
  check(retired>=2 && retired<=64,"SMC guard retirement");
  scalar_steps(scalar.cpu,retired,"SMC target");same(native.cpu,scalar.cpu,"SMC target");
  // A debugger trace requests instruction-granular execution.
  reset_state(native.cpu,entry,7);
  native.cpu.step_trace_hook=[](const auto&){};
  check(native.cpu.try_ether_arm64_block(64)==0,"chain ignored active trace hook");
  native.cpu.step_trace_hook={};
  std::cout<<"JIT_CHAIN_BUDGET_PASS grants=14 smc=1 bus=1 trace=1\n";
}

void chain_interrupt() {
  struct Result {
    std::array<std::uint64_t,16> regs;
    std::uint64_t ip,irq_ip,irq_steps,steps,ticks;
    std::uint32_t flags;
  };
  const auto execute=[](bool translated) {
    PcMachine m;boot(m,translated);install_chain(m.cpu);
    if(translated)warm_chain(m.cpu);
    reset_state(m.cpu,entry,7);
    if(!translated)m.enable_boot_acceleration(false);
    auto& c=m.cpu;
    c.idtr={0xfff,0xd000};
    c.write64(0xd000+0x40*16,0xc000ULL|(0x18ULL<<16)|(0x8eULL<<40));
    c.write64(0xd000+0x40*16+8,0);
    put(c,0xc000,{0x49,0xff,0xc5,0x48,0xcf}); // INC R13; IRETQ.
    std::uint64_t ticks=0,irq_ip=0,irq_steps=0;
    const auto start=c.instructions;
    constexpr unsigned deadline=17;
    m.device_step_hook=[&] {
      if(++ticks!=deadline)return;
      irq_ip=c.eip;irq_steps=c.instructions-start;
      check(c.raise_external_irq(0x40),"IRQ delivery failed");
    };
    m.device_batch_limit_hook=[&](unsigned budget) {
      return ticks<deadline?std::min(budget,unsigned(deadline-ticks)):budget;
    };
    m.device_batch_advance_hook=[&](unsigned extra){ticks+=extra;};
    m.run(257);
    check(!c.fault && !c.halted,"chain IRQ fixture faulted");
    return Result{c.regs,c.eip,irq_ip,irq_steps,c.instructions-start,ticks,c.eflags};
  };
  const auto a=execute(true),b=execute(false);
  check(a.regs==b.regs && a.ip==b.ip && a.flags==b.flags && a.irq_ip==b.irq_ip &&
        a.irq_steps==b.irq_steps && a.steps==b.steps && a.ticks==b.ticks,
        "native chain crossed an IRQ grant or saved stale EFLAGS");
  std::cout<<"JIT_CHAIN_IRQ_PASS irq_step="<<a.irq_steps<<" exact_state=1 exact_ticks=1\n";
}

void inherited_partial_flags() {
  PcMachine native,scalar;boot(native,true);boot(scalar,false);
  for(unsigned cc=0;cc<16;++cc)for(bool increment:{false,true}) {
    for(auto* c:{&native.cpu,&scalar.cpu}) {
      put(*c,heads[0],jump(heads[0],heads[1],{0x83,0xc0,1}));
      put(*c,heads[1],jump(heads[1],heads[2],{0xff,std::uint8_t(increment?0xc2:0xca)}));
      put(*c,heads[2],jump(heads[2],heads[3],{0x89,0xf6},cc));
      put(*c,heads[3],{0xf4});
    }
    for(auto at:{heads[0],heads[1],heads[2]}) {reset_state(native.cpu,at,7);warm(native.cpu,2);}
    for(auto value:{0ULL,0xffffffffULL,0x7fffffffULL,0x80000000ULL}) {
      for(auto* c:{&native.cpu,&scalar.cpu})reset_state(*c,heads[0],value);
      const auto retired=native.cpu.try_ether_arm64_block(6);
      check(retired==6,"partial flags chain did not retire all blocks");
      scalar_steps(scalar.cpu,retired,"partial flags");same(native.cpu,scalar.cpu,"partial flags");
      ++differential_cases;
    }
  }
  std::cout<<"JIT_PARTIAL_FLAGS_PASS inc_dec=1 carry=1 conditions=16\n";
}
void decoder_and_machine_code() {
#ifndef ETHER_JIT_BASELINE
  for(const auto& bytes:std::array<std::vector<std::uint8_t>,4>{{
      {0x89,0xc0,0x89,0xdb,0x0f,0x0b},     // UD2 after a valid prefix.
      {0x89,0xc0,0x89,0xdb,0x0f,0x38,0xff},
      {0x89,0xc0,0x89,0xdb,0xf0,0x0f,0xc1,0x03},
      {0x89,0xc0,0x89,0xdb,0x67,0x8b,0x00}
    }}) {
    check(!arm64::decode_jit(bytes.data(),bytes.size(),entry,true,true).can_translate(),
          "unsupported suffix admitted a partial JIT block");
  }
  PcMachine m;boot(m,true);
  put(m.cpu,entry,{0x89,0xc0,0x89,0xdb,0x0f,0x0b});
  const auto regs=m.cpu.regs;const auto flags=m.cpu.eflags;
  for(unsigned i=0;i<5;++i)check(m.cpu.try_ether_arm64_block(64)==0,"unsupported block retired native work");
  check(m.cpu.regs==regs && m.cpu.eflags==flags && m.cpu.eip==entry,"strict fallback changed state");
#if defined(MUNDO_X_ETHER_ARM64_BLOCKS)
  for(unsigned width:{1U,2U,4U,8U})for(unsigned cc:{4U,5U}) {
    const auto bytes=branch_program(true,width,cc,false);
    const auto block=arm64::decode_jit(bytes.data(),bytes.size(),entry);
    const arm64::Emitter emit(block);
    bool cbz=false;
    for(auto word:emit.words())cbz|=(word&0x7e00001fU)==0x34000009U;
    check(cbz,"exact TEST/Jcc did not emit CBZ/CBNZ on W/X9");
  }
  const auto bytes=branch_program(false,8,4,false,127);
  const auto block=arm64::decode_jit(bytes.data(),bytes.size(),entry);
  const arm64::Emitter emitted(block);
  check(std::find(emitted.words().begin(),emitted.words().end(),0xf100013fU|(127U<<10))!=emitted.words().end(),
        "exact CMP/Jcc did not emit CMP X9,#imm");
#endif
#endif
  std::cout<<"JIT_STRICT_DECODE_PASS\n";
}
void benchmark() {
  PcMachine native,scalar;boot(native,true);boot(scalar,false);
  install_chain(native.cpu);install_chain(scalar.cpu);warm_chain(native.cpu);
  constexpr unsigned dispatches=2000,grant=64, samples=5;
  std::array<std::uint64_t,samples> n{},s{};
  for(unsigned sample=0;sample<samples;++sample) {
    for(auto* c:{&native.cpu,&scalar.cpu})reset_state(*c,entry,7);
    auto start=std::chrono::steady_clock::now();
    for(unsigned i=0;i<dispatches;++i)check(native.cpu.try_ether_arm64_block(grant)==grant,"benchmark grant");
    n[sample]=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count();
    start=std::chrono::steady_clock::now();
    for(unsigned i=0;i<dispatches*grant;++i)check(scalar.cpu.step()==StepResult::Executed,"benchmark scalar fault");
    s[sample]=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count();
    same(native.cpu,scalar.cpu,"benchmark result");
  }
  std::sort(n.begin(),n.end());std::sort(s.begin(),s.end());
  const auto& stats=native.cpu.ether_arm64_stats();
  std::cout<<"JIT_BENCH {\"execution\":\"aarch64-test-runner\",\"guest_steps_per_sample\":"
    <<dispatches*grant<<",\"samples\":"<<samples<<",\"native_median_ns\":"<<n[samples/2]
    <<",\"scalar_median_ns\":"<<s[samples/2]<<",\"native_compile_ns\":"<<stats.native_compile_ns
    <<",\"translated\":"<<stats.translated<<",\"native_steps\":"<<stats.steps
    <<",\"compiled_evictions\":"<<stats.compiled_evictions;
#ifndef ETHER_JIT_BASELINE
  std::cout<<",\"chain_links\":"<<stats.chain_links<<",\"lazy_flags_overwritten\":"<<stats.lazy_flags_overwritten
    <<",\"lazy_flags_evaluated\":"<<stats.lazy_flags_evaluated;
#endif
  std::cout<<"}\n";
}
}
int main(int argc,char** argv) {
  try {
    if(!Cpu::ether_arm64_host()) { std::cout<<"JIT_SAFETY_SKIP native ARM64 execution required\n";return 77; }
    const bool bench_only=argc>1 && std::string(argv[1])=="--bench-only";
    if(!bench_only) {
      decoder_and_machine_code();
      flag_readers_and_fusions();
      chain_and_budget();
      chain_interrupt();
      inherited_partial_flags();
    }
    benchmark();
    std::cout<<"JIT_SAFETY_PASS {\"checks\":"<<checks<<",\"differential_cases\":"<<differential_cases<<"}\n";
  } catch(const std::exception& e) {std::cerr<<"JIT_SAFETY_FAIL "<<e.what()<<"\n";return 1;}
}
