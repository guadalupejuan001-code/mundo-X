#pragma once
#include "code.hpp"
#include "../ir.hpp"
#include <stdexcept>

// Operaciones de MXIR en A64 little-endian. x9, x10, x11 son argumentos,
// x9 es el resultado. Temporales x12..x14, v0..v7 y v16..v27. La base
// del contexto es X0 para hojas o X19 si hay llamadas.
namespace mx::a64 {
namespace ops {

// Si offset > size, SUBS limpia C y CCMP deja NZCV en 0. En otro caso
// CCMP compara el espacio disponible con el ancho sin sumar offset + ancho.
inline void span(Code& a, unsigned offset, unsigned count, bool literal=false){
    a.put(0xeb00000cu|((a.context_base+1)<<5)|(offset<<16));                   // subs x12,size,Xoff
    a.put((literal?0xfa402980u:0xfa402180u)|(count<<16));// ccmp x12,N,#0,hs
    a.cond(3,a.range_error);                             // b.lo
}

inline void memory(Code& a,const std::string& op,unsigned offset,unsigned value){
    const bool load=op[0]=='l';
    const auto bits=op.substr(load?4:5);
    const unsigned size=bits=="8"?0:bits=="16"?1:bits=="32"?2:bits=="64"?3:4;
    if(size>3)throw std::runtime_error("ancho de memoria A64 inválido");
    // For one byte the unsigned comparison also rejects offset == size.
    if(size==0){
        a.put(0xeb00001fu|((a.context_base+1)<<16)|(offset<<5)); // cmp offset,size
        a.cond(2,a.range_error);                                 // b.hs
    }else span(a,offset,1u<<size,true);
    a.put((size<<30)|(load?0x38606800u:0x38206800u)|(offset<<16)|
          (a.context_base<<5)|value);
}

inline void fill(Code& a){
    const int loop=a.label(),small=a.label(),vec=a.label(),tail=a.label();
    const int bytes=a.label(),done=a.label();
    span(a,9,10);
    a.cbz(10,done);
    a.put(0x8b090009u|(a.context_base<<5));   // add x9,mem,x9
    a.put(0x4e010d60u);   // dup v0.16b,w11
    a.put(0xd346fd4cu);   // lsr x12,x10,#6
    a.cbz(12,small);
    a.put(0x9240154au);   // and x10,x10,#63
    a.bind(loop);
    a.put(0xac810120u);   // stp q0,q0,[x9],#32
    a.put(0xac810120u);   // stp q0,q0,[x9],#32
    a.put(0xd100058cu);   // sub x12,x12,#1
    a.cbnz(12,loop);
    a.bind(small);
    a.put(0xf100415fu);   // cmp x10,#16
    a.cond(3,tail);
    a.bind(vec);
    a.put(0x3c810520u);   // str q0,[x9],#16
    a.put(0xd100414au);   // sub x10,x10,#16
    a.put(0xf100415fu);   // cmp x10,#16
    a.cond(2,vec);
    a.bind(tail);
    a.cbz(10,done);
    a.bind(bytes);
    a.put(0x3800152bu);   // strb w11,[x9],#1
    a.put(0xd100054au);   // sub x10,x10,#1
    a.cbnz(10,bytes);
    a.bind(done);
}

// La carga completa de cada bloque precede a su escritura, incluso con
// solapamiento parcial. En sentido inverso las direcciones se predecrementan.
inline void copy_side(Code& a,bool reverse,int done){
    const int wide=a.label(),small=a.label(),vec=a.label(),tail=a.label(),bytes=a.label();
    if(reverse){
        a.put(0x8b0b0129u);   // add x9,x9,x11
        a.put(0x8b0b014au);   // add x10,x10,x11
    }
    a.put(reverse?0xd346fd6cu:0xd347fd6cu); // x12 = n / (64 o 128)
    a.cbz(12,small);
    a.put(reverse?0x9240156bu:0x9240196bu); // x11 = resto
    a.bind(wide);
    if(reverse){
        a.put(0xadff0540u); // ldp q0,q1,[x10,#-32]!
        a.put(0xadff0d42u); // ldp q2,q3,[x10,#-32]!
        a.put(0xadbf0520u); // stp q0,q1,[x9,#-32]!
        a.put(0xadbf0d22u); // stp q2,q3,[x9,#-32]!
    }else{
        // Cuatro pares con desplazamientos independientes de la base.
        a.put(0xad400540u); // ldp q0,q1,[x10]
        a.put(0xad410d42u); // ldp q2,q3,[x10,#32]
        a.put(0xad421544u); // ldp q4,q5,[x10,#64]
        a.put(0xad431d46u); // ldp q6,q7,[x10,#96]
        a.put(0x9102014au); // add x10,x10,#128
        a.put(0xad000520u); // stp q0,q1,[x9]
        a.put(0xad010d22u); // stp q2,q3,[x9,#32]
        a.put(0xad021524u); // stp q4,q5,[x9,#64]
        a.put(0xad031d26u); // stp q6,q7,[x9,#96]
        a.put(0x91020129u); // add x9,x9,#128
    }
    a.put(0xf100058cu);      // subs x12,x12,#1
    a.cond(1,wide);
    a.bind(small);
    a.put(0xd344fd6cu);      // lsr x12,x11,#4
    a.cbz(12,tail);
    a.put(0x92400d6bu);      // and x11,x11,#15
    a.bind(vec);
    a.put(reverse?0x3cdf0d40u:0x3cc10540u); // ldr q0 desde x10
    a.put(reverse?0x3c9f0d20u:0x3c810520u); // str q0 hacia x9
    a.put(0xd100058cu);      // sub x12,x12,#1
    a.cbnz(12,vec);
    a.bind(tail);
    a.cbz(11,done);
    a.bind(bytes);
    a.put(reverse?0x385ffd4du:0x3840154du); // ldrb w13 desde x10
    a.put(reverse?0x381ffd2du:0x3800152du); // strb w13 hacia x9
    a.put(0xd100056bu);      // sub x11,x11,#1
    a.cbnz(11,bytes);
}
inline void copy(Code& a){
    const int reverse=a.label(),done=a.label();
    span(a,9,11);
    span(a,10,11);
    a.cbz(11,done);
    // Retroceder solo si src < dst y dst-src < n. El valor NZCV=2
    // conserva C=1 cuando dst < src, sin depender del posible desborde.
    a.put(0xeb0a012cu);      // subs x12,x9,x10
    a.cond(0,done);
    a.put(0xfa4b2182u);      // ccmp x12,x11,#2,hs
    a.put(0x8b090009u|(a.context_base<<5));      // add x9,mem,x9
    a.put(0x8b0a000au|(a.context_base<<5));      // add x10,mem,x10
    a.cond(3,reverse);       // b.lo
    copy_side(a,false,done);
    a.b(done);
    a.bind(reverse);
    copy_side(a,true,done);
    a.bind(done);
}

inline void find(Code& a){
    const int wide=a.label(),small=a.label();
    const int vec=a.label(),found=a.label(),tail=a.label(),done=a.label();
    span(a,9,10);
    a.put(0x8b090009u|(a.context_base<<5));      // add x9,mem,x9
    a.put(0x53001d6bu);      // uxtb w11,w11
    a.put(0xaa1f03ecu);      // mov x12,xzr
    a.put(0x4e010d60u);      // dup v0.16b,w11
    a.put(0xd346fd4eu);      // lsr x14,x10,#6
    a.cbz(14,small);
    a.bind(wide);
    a.put(0xad400921u);      // ldp q1,q2,[x9]
    a.put(0xad411123u);      // ldp q3,q4,[x9,#32]
    for(unsigned i=1;i<=4;++i)
        a.put(0x6e208c00u|(i<<5)|i); // cmeq vi.16b,vi.16b,v0.16b
    a.put(0x4ea21c21u);      // orr v1.16b,v1.16b,v2.16b
    a.put(0x4ea41c63u);      // orr v3.16b,v3.16b,v4.16b
    a.put(0x4ea31c21u);      // orr v1.16b,v1.16b,v3.16b
    a.put(0x0f0c8421u);      // shrn v1.8b,v1.8h,#4
    a.put(0x9e66002du);      // fmov x13,d1
    a.cbnz(13,small);        // reexaminar el bloque con coincidencia en orden
    a.put(0x91010129u);      // add x9,x9,#64
    a.put(0x9101018cu);      // add x12,x12,#64
    a.put(0xf10005ceu);      // subs x14,x14,#1
    a.cond(1,wide);
    a.bind(small);
    a.put(0xcb0c014eu);      // sub x14,x10,x12
    a.put(0xd344fdceu);      // lsr x14,x14,#4
    a.cbz(14,tail);
    a.bind(vec);
    a.put(0x3cc10521u);      // ldr q1,[x9],#16
    a.put(0x6e208c21u);      // cmeq v1.16b,v1.16b,v0.16b
    a.put(0x0f0c8421u);      // shrn v1.8b,v1.8h,#4
    a.put(0x9e66002du);      // fmov x13,d1
    a.cbnz(13,found);
    a.put(0x9100418cu);      // add x12,x12,#16
    a.put(0xd10005ceu);      // sub x14,x14,#1
    a.cbnz(14,vec);
    a.bind(tail);
    a.put(0xeb0a019fu);      // cmp x12,x10
    a.cond(0,done);
    a.put(0x3840152du);      // ldrb w13,[x9],#1
    a.put(0xeb0b01bfu);      // cmp x13,x11
    a.cond(0,done);
    a.put(0x9100058cu);      // add x12,x12,#1
    a.b(tail);
    // Cada byte coincidente tiene cuatro bits a uno tras SHRN.
    a.bind(found);
    a.put(0xdac001adu);      // rbit x13,x13
    a.put(0xdac011adu);      // clz x13,x13
    a.put(0x8b4d098cu);      // add x12,x12,x13,lsr #2
    a.bind(done);
    a.mov(9,12);
}

// Hasta 1024 bloques de 64 bytes por reducción. La suma absoluta de todos
// los productos del tramo cabe en 2^30. Extender a i64 antes del siguiente.
inline void vector_dot(Code& a,bool dotprod){
    const int chunk=a.label(),loop=a.label(),tail=a.label();
    a.bind(chunk);
    a.put(0xd346fd6cu);     // lsr x12,x11,#6
    a.cbz(12,tail);
    a.put(0xf110019fu);     // cmp x12,#1024
    a.put(0xd280800du);     // mov x13,#1024
    a.put(0x9a8d318cu);     // csel x12,x12,x13,lo
    a.put(0xcb0c196bu);     // sub x11,x11,x12,lsl #6
    for(unsigned k=0;k<4;++k)a.put(0x4f000400u|k); // movi vk.4s,#0
    a.bind(loop);
    a.put(0xad401524u);     // ldp q4,q5,[x9]
    a.put(0xad404550u);     // ldp q16,q17,[x10]
    a.put(0xad411d26u);     // ldp q6,q7,[x9,#32]
    a.put(0xad414d52u);     // ldp q18,q19,[x10,#32]
    a.put(0x91010129u);     // add x9,x9,#64
    a.put(0x9101014au);     // add x10,x10,#64
    if(dotprod){
        for(unsigned k=0;k<4;++k)
            a.put(0x4e909480u | (k<<16) | (k<<5) | k); // sdot vk.4s,v(4+k).16b,v(16+k).16b
    }else{
        // Cada producto i8 con signo cabe en i16. SADALP lo extiende a
        // i32 antes de sumar por pares, incluso para dos veces (-128)^2.
        for(unsigned k=0;k<4;++k){
            const Word fields=(k<<16)+(k<<5)+(k<<1);
            a.put(0x0e30c094u+fields); // smull  v(20+2k).8h,v(4+k).8b,v(16+k).8b
            a.put(0x4e30c095u+fields); // smull2 v(21+2k).8h,v(4+k).16b,v(16+k).16b
        }
        for(unsigned half=0;half<2;++half)
            for(unsigned k=0;k<4;++k)
                a.put(0x4e606a80u+((2*k+half)<<5)+k); // sadalp vk.4s,v(20+2k+half).8h
    }
    a.put(0xd100058cu);     // sub x12,x12,#1
    a.cbnz(12,loop);
    a.put(0x4ea18400u);     // add v0.4s,v0.4s,v1.4s
    a.put(0x4ea38442u);     // add v2.4s,v2.4s,v3.4s
    a.put(0x4ea28400u);     // add v0.4s,v0.4s,v2.4s
    a.put(0x4eb1b800u);     // addv s0,v0.4s
    a.put(0x1e26000cu);     // fmov w12,s0
    a.put(0x8b2cc1ceu);     // add x14,x14,w12,sxtw
    a.b(chunk);
    a.bind(tail);
}
inline void dot(Code& a,bool dotprod){
    const int loop=a.label(),done=a.label();
    span(a,9,11);
    span(a,10,11);
    a.put(0x8b090009u|(a.context_base<<5));     // add x9,mem,x9
    a.put(0x8b0a000au|(a.context_base<<5));     // add x10,mem,x10
    a.put(0xaa1f03eeu);     // mov x14,xzr
    vector_dot(a,dotprod);
    a.cbz(11,done);
    a.bind(loop);
    a.put(0x3880152cu);     // ldrsb x12,[x9],#1
    a.put(0x3880154du);     // ldrsb x13,[x10],#1
    a.put(0x9b0d398eu);     // madd x14,x12,x13,x14
    a.put(0xd100056bu);     // sub x11,x11,#1
    a.cbnz(11,loop);
    a.bind(done);
    a.mov(9,14);
}
} // namespace ops

inline void operation(Code& a,const mx::Inst& t,bool dotprod){
    const auto& op=t.op;
    if(op=="size")a.mov(9,a.context_base+1);
    else if(op=="+")a.put(0x8b0a0129u); // add x9,x9,x10
    else if(op=="-")a.put(0xcb0a0129u); // sub
    else if(op=="*")a.put(0x9b0a7d29u); // mul
    else if(op=="&")a.put(0x8a0a0129u); // and
    else if(op=="|")a.put(0xaa0a0129u); // orr
    else if(op=="^")a.put(0xca0a0129u); // eor
    else if(op=="<<")a.put(0x9aca2129u); // lslv
    else if(op==">>")a.put(0x9aca2529u); // lsrv
    else if(op=="rotl" || op=="rotr"){
        if(op=="rotl")a.put(0xcb0a03eau); // neg x10,x10
        a.put(0x9aca2d29u);                // rorv x9,x9,x10
    }else if(op=="neg")a.put(0xcb0903e9u); // neg x9,x9
    else if(op=="~")a.put(0xaa2903e9u);   // mvn x9,x9
    else if(op=="!"){
        a.put(0xf100013fu); // cmp x9,#0
        a.put(0x9a9f17e9u); // cset x9,eq
    }else if(op=="/" || op=="%"){
        a.cbz(10,a.division_error);
        if(op=="/")a.put(0x9aca0929u); // udiv x9,x9,x10
        else{
            a.put(0x9aca092cu); // udiv x12,x9,x10
            a.put(0x9b0aa589u); // msub x9,x12,x10,x9
        }
    }else if(op=="clz" || op=="ctz"){
        if(op=="ctz")a.put(0xdac00129u); // rbit x9,x9
        a.put(0xdac01129u); // clz x9,x9
    }else if(op=="popcount"){
        a.put(0x9e670120u); // fmov d0,x9
        a.put(0x0e205800u); // cnt v0.8b,v0.8b
        a.put(0x0e31b800u); // addv b0,v0.8b
        a.put(0x0e013c09u); // umov w9,v0.b[0]
    }else if(op=="bswap16" || op=="bswap32" || op=="bswap64"){
        a.put(op=="bswap64"?0xdac00d29u:0x5ac00929u); // rev X9,X9 o W9,W9
        if(op=="bswap16")a.put(0x53107d29u); // lsr w9,w9,#16
    }else if(op=="uniform_dot"){
        a.put(0x93401d29u); // sxtb x9,w9
        a.put(0x9b097d29u); // mul x9,x9,x9
        a.put(0x9b0a7d29u); // mul x9,x9,x10
    }else if(op=="uniform_find"){
        a.put(0xca0b0129u); // eor x9,x9,x11
        a.put(0xf2401d3fu); // tst x9,#255
        a.put(0x9a8a03e9u); // csel x9,xzr,x10,eq
    }
    else if(op=="fill8")ops::fill(a);
    else if(op=="copy")ops::copy(a);
    else if(op=="find8")ops::find(a);
    else if(op=="dot_i8")ops::dot(a,dotprod);
    else{
        unsigned cond=op=="=="?0:op=="!="?1:op==">="?2:op=="<"?3:op==">"?8:op=="<="?9:16;
        if(cond>=16)throw std::runtime_error("operación A64 desconocida "+op);
        a.put(0xeb0a013fu);                    // cmp x9,x10
        a.put(0x9a9f07e9u | ((cond^1u)<<12)); // cset x9,cond
    }
}
} // namespace mx::a64
