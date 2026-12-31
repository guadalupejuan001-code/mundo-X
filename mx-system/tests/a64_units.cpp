// Target-independent tests of the A64 encoder and ELF object builder.
#include "arm64/backend.hpp"
#include <iostream>
#include <stdexcept>
#include <algorithm>

using namespace mx::a64;
static void check(bool ok,const char* reason){if(!ok)throw std::runtime_error(reason);}
int main(){
    Code b("mx_long");
    int end=b.label(),head=b.label();
    b.bind(head);b.cond(3,end);
    b.call("leaf");
    for(int i=0;i<262200;++i)b.put(0xd503201fu);
    b.cbz(9,head);b.bind(end);b.put(0xd65f03c0u);
    auto f=b.finish();
    check(f.words[0]==0x54000042u,"inverted long B.LO");
    check(f.words[1]==(0x14000000u|Word(f.words.size()-2)),"B range");
    check(f.words[f.words.size()-3]==0xb5000049u,"long CBZ");
    check(f.words[f.words.size()-2]==(0x14000000u|((2u-Word(f.words.size()))&0x03ffffffu)),"long back edge");
    check(f.calls.at(0).word==2 && f.words.at(2)==0x94000000u,"relocated index");
    bool fail=false;
    try{(void)elf({f});}catch(const std::invalid_argument&){fail=true;}
    check(fail,"dangling callee");
    auto bytes=elf({f,{"mx_leaf",{0xd65f03c0u},{}}});
    check(bytes.at(18)==183 && bytes.at(60)==7,"ELF arch or section count");
    Code c("mx_missing");
    c.b(c.label());fail=false;
    try{(void)c.finish();}catch(const std::runtime_error&){fail=true;}
    check(fail,"unbound label");
    auto p=mx::parse("backend system; fn primera(p:u64)->u64{while load8(p)<5{store8(p,load8(p)+1);}return 77;}");
    auto& fn=p.funcs.front();Frame frame(fn);
    check(fn.code.front().op=="label","loop test setup");
    for(auto& t:fn.code){
        if(t.op=="jmp")break;
        if(t.dst>=0)check(frame.homes[t.dst].reg!=frame.homes[0].reg,"loop parameter lifetime");
    }
    std::cout<<"MX04_UNITS_PASS long_branches=2 relocation=1 lifetime=1\n";
}
