#pragma once
#include "code.hpp"
#include <array>
#include <map>
#include <numeric>

namespace mx::a64 {
// X0..X2 carry the memory ABI. X9..X14 are scratch. X18 is reserved.
// Only leaf functions may keep virtual values in X3..X8 across operations.
// Non-leaves use callee-saved registers and a 16-byte aligned outgoing area.
struct Frame {
    struct Home { unsigned reg=0,slot=0; };
    std::vector<Home> homes;
    std::vector<unsigned> saved;
    unsigned outgoing=0,frame=0;
    bool calls=false;
    explicit Frame(const Function& f):homes(f.regs) {
        const int n=int(f.code.size());
        std::vector<int> start(f.regs,n),last(f.regs,-1),order(f.regs);
        std::map<U,int> labels;
        for(int i=0;i<f.params;i++)start[i]=last[i]=0;
        auto touch=[&](int r,int i){
            start.at(r)=std::min(start.at(r),i);
            last.at(r)=std::max(last.at(r),i);
        };
        for(int i=0;i<n;i++){
            const auto& t=f.code[i];
            if(t.op=="label")labels.emplace(t.imm,i);
            if(t.op=="call"){
                calls=true;
                if(t.args.size()>5)outgoing=std::max(outgoing,unsigned(t.args.size()-5));
            }
            for(int r:t.args)touch(r,i);
            if(t.dst>=0)touch(t.dst,i);
        }
        // A value already available at a loop header can be needed again on
        // the next iteration even if its last textual use is early in the loop.
        for(int i=0;i<n;i++){
            const auto& t=f.code[i];
            if(t.op!="jmp" && t.op!="jz" && t.op!="a64.branch")continue;
            auto head=labels.at(t.imm);
            if(head>=i)continue;
            for(int v=0;v<f.regs;++v)
                if(start[v]<=head && last[v]>=head)last[v]=std::max(last[v],i);
        }
        std::iota(order.begin(),order.end(),0);
        std::stable_sort(order.begin(),order.end(),[&](int a,int b){return start[a]<start[b];});
        std::array<int,29> busy;
        busy.fill(-1);
        std::vector<unsigned> allowed;
        if(!calls)for(unsigned r=3;r<=8;r++)allowed.push_back(r);
        // X9..X14 are operation scratch registers. X15..X17 are only
        // safe across local code without BL or linker-generated veneers.
        if(!calls)for(unsigned r=15;r<=17;r++)allowed.push_back(r);
        if(calls)saved={19,20,21};
        for(unsigned r=calls?22:19;r<=28;r++)allowed.push_back(r);
        unsigned slots=outgoing;
        for(int v:order){
            if(last[v]<0)continue;
            for(unsigned r:allowed)if(busy[r]<start[v]){
                homes[v].reg=r;
                if(busy[r]<0 && r>=19)saved.push_back(r);
                busy[r]=last[v];break;
            }
            if(!homes[v].reg)homes[v].slot=slots++;
        }
        frame=((slots+unsigned(saved.size())+1)/2)*16;
    }
    static void stack(Code& a,bool load,unsigned reg,unsigned slot){
        if(slot>4095)throw std::runtime_error("desplazamiento de pila ARM64 demasiado grande");
        a.put((load?0xf94003e0u:0xf90003e0u)|(slot<<10)|reg);
    }
    void get(Code& a,unsigned reg,int v)const{
        auto h=homes.at(v);
        if(h.reg)a.mov(reg,h.reg);else stack(a,true,reg,h.slot);
    }
    void set(Code& a,int v,unsigned reg)const{
        auto h=homes.at(v);
        if(h.reg)a.mov(h.reg,reg);else stack(a,false,reg,h.slot);
    }
    void preserve(Code& a,bool load)const{
        for(unsigned j=0;j<saved.size();){
            unsigned top=frame/8-1-j;
            if(j+1<saved.size() && top<=64){
                a.put((load?0xa94003e0u:0xa90003e0u)|((top-1)<<15)|
                      (saved[j]<<10)|saved[j+1]);
                j+=2;
            }else stack(a,load,saved[j++],top);
        }
    }
    void prologue(Code& a,int params)const{
        a.context_base=calls?19:0;
        if(calls){
            a.put(0xa9bf7bfdu); // stp x29,x30,[sp,#-16]!
            a.put(0x910003fdu); // mov x29,sp
        }
        unsigned left=frame;
        while(left>=4096){
            a.put(0xd14007ffu); // sub sp,sp,#1,lsl #12
            stack(a,false,31,0);
            left-=4096;
        }
        if(left)a.put(0xd10003ffu|(left<<10));
        preserve(a,false);
        if(calls)for(unsigned i=0;i<3;++i)a.mov(19+i,i);
        for(int i=0;i<params;i++){
            if(i<5)set(a,i,unsigned(i+3));
            else{
                stack(a,true,9,frame/8+(calls?2:0)+unsigned(i-5));
                set(a,i,9);
            }
        }
    }
    void epilogue(Code& a)const{
        preserve(a,true);
        if(frame%4096)a.put(0x910003ffu|((frame%4096)<<10));
        if(frame>=4096)a.put(0x914003ffu|((frame/4096)<<10));
        if(calls)a.put(0xa8c17bfdu); // ldp x29,x30,[sp],#16
        a.put(0xd65f03c0u);
    }
};
} // namespace mx::a64
