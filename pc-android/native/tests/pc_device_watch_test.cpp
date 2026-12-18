#include "memory_fabric.hpp"
#include <cstdio>
int main(){
  cosmic_pc::MemoryFabric m(1ull<<30);
  auto id=m.add_device_watch(256ull<<20, 64ull<<20);
  std::uint8_t b[10]={1};
  m.write_block((256ull<<20)+4096*7+5,b,10);
  m.write_block(0,b,10);               // fuera del tramo
  m.write_block((256ull<<20)+4096*9+4090,b,10); // cruza dos páginas
  auto& w=m.device_watch(id);
  std::printf("paginas=%zu primeras=%u,%u,%u full=%d\n",w.pages().size(),w.pages()[0],w.pages()[1],w.pages()[2],w.full());
  m.acknowledge_device_watch(id);
  std::printf("tras acuse=%zu\n",m.device_watch(id).pages().size());
  return m.device_watch(id).pages().empty() ? 0 : 1;
}
