#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace mx {
using U = std::uint64_t;
struct Inst {
    std::string op;
    int dst = -1;
    std::vector<int> args;
    U imm = 0;              // literal or label
    std::string callee;     // unprefixed name for "call"
    int line = 0;
};
struct Function {
    std::string name;
    int params = 0;         // parameters occupy registers 0 .. params-1
    int regs = 0;           // total number of virtual registers
    std::vector<Inst> code;
};
struct Program {
    std::vector<Function> funcs;
};
// u64 operations. Expressions evaluate left-to-right, including arguments.
// const (imm), mov(x), neg(x), ~(x), !(x), size().
// Binary ops named by symbol: + - * / % & | ^ << >> == != < <= > >=
// unsigned comparisons -> 0/1, wrap modulo 2^64, shifts & 63. No && or ||.
// bswap16(x),bswap32(x),bswap64(x) truncate then swap; popcount(x),
// clz(x),ctz(x) (both 64 on zero), rotl(x,n),rotr(x,n) n&63.
// load8/16/32/64(offset) -> u64 LE, store8/16/32/64(offset,x) LE.
// find8(start,count,byte) -> relative index, count on miss. Low 8 bits.
// fill8(start,count,byte) like memset, copy(dst,src,count) like memmove.
// dot_i8(a,b,count) -> signed byte dot sum with wrapping u64 addition.
// Optimizer only, on proven uniform regions or single-byte contributions:
// uniform_find(byte,n,needle) and uniform_dot(byte,n) over that same span.
// No result (dst=-1) for store*,fill8,copy,label,jmp,jz,ret,nop.
// label (imm), jmp (imm), jz(cond) branches to imm on zero, ret(x).
// call(args...) -> u64, name in callee. Source syntax builtin names = op.
// Traps first invalid range -> 1, div/rem by zero -> 2. Return 0 on trap,
// propagate immediately. Valid range iff offset<=size && count<=size-offset.
// Empty ranges at size legal. No write on failure of a checked operation.
// C ABI: uint64_t mx_NAME(uint8_t* mem,uint64_t size,uint64_t* err, ...u64)
// Caller supplies valid byte span, separate valid err counter initialized 0.
// Parser rejects recursion. No runtime, imports or output required for codegen.
} // namespace mx
