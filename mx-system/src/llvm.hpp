#pragma once
#include "ir.hpp"
#include <sstream>
#include <map>
#include <stdexcept>
#include <utility>

// LLVM IR para Linux/Android de 64 bits little-endian (AArch64 y x86-64).
// Emitimos texto con punteros opacos. La construcción de mxc no requiere LLVM.
namespace mx {
namespace llvm_detail {

// Los intrínsecos conservan la semántica al cambiar de arquitectura.
// Una llamada a memchr de longitud cero se evita incluso si mem == nullptr.
inline const char* declarations() {
    return R"IR(declare i16 @llvm.bswap.i16(i16)
declare i32 @llvm.bswap.i32(i32)
declare i64 @llvm.bswap.i64(i64)
declare i64 @llvm.ctpop.i64(i64)
declare i64 @llvm.ctlz.i64(i64, i1 immarg)
declare i64 @llvm.cttz.i64(i64, i1 immarg)
declare i64 @llvm.fshl.i64(i64, i64, i64)
declare i64 @llvm.fshr.i64(i64, i64, i64)
declare void @llvm.memmove.p0.p0.i64(ptr, ptr, i64, i1 immarg)
declare void @llvm.memset.p0.i64(ptr, i8, i64, i1 immarg)
declare ptr @memchr(ptr, i32, i64)

)IR";
}
inline const char* find_helper(){
    return R"IR(define internal i64 @mx.find(ptr %start, i64 %n, i64 %v) {
entry:
  %empty = icmp eq i64 %n, 0
  br i1 %empty, label %zero, label %scan
zero:
  ret i64 0
scan:
  %lo = trunc i64 %v to i8
  %byte = zext i8 %lo to i32
  %p = call ptr @memchr(ptr %start, i32 %byte, i64 %n)
  %miss = icmp eq ptr %p, null
  %a = ptrtoint ptr %start to i64
  %b = ptrtoint ptr %p to i64
  %off = sub i64 %b, %a
  %index = select i1 %miss, i64 %n, i64 %off
  ret i64 %index
}

; En 65536 productos de int8 la suma absoluta tiene cota 2^30.
; El bucle interior permite reducción SIMD en i32. Cada bloque se
; extiende con signo a i64 antes de acumular módulo 2^64.
)IR";
}
inline const char* dot_helper(){
    return R"IR(define internal i64 @mx.dot(ptr %a, ptr %b, i64 %n) {
entry:
  %empty = icmp eq i64 %n, 0
  br i1 %empty, label %zero, label %chunk
zero:
  ret i64 0
chunk:
  %start = phi i64 [ 0, %entry ], [ %end, %accumulate ]
  %sum = phi i64 [ 0, %entry ], [ %total, %accumulate ]
  %left = sub i64 %n, %start
  %last = icmp ule i64 %left, 65536
  %count = select i1 %last, i64 %left, i64 65536
  %end = add i64 %start, %count
  br label %loop
loop:
  %i = phi i64 [ %start, %chunk ], [ %next, %loop ]
  %part = phi i32 [ 0, %chunk ], [ %partial, %loop ]
  %p = getelementptr i8, ptr %a, i64 %i
  %q = getelementptr i8, ptr %b, i64 %i
  %x = load i8, ptr %p, align 1
  %y = load i8, ptr %q, align 1
  %sx = sext i8 %x to i32
  %sy = sext i8 %y to i32
  %xy = mul i32 %sx, %sy
  %partial = add i32 %part, %xy
  %next = add i64 %i, 1
  %done = icmp eq i64 %next, %end
  br i1 %done, label %accumulate, label %loop
accumulate:
  %wide = sext i32 %partial to i64
  %total = add i64 %sum, %wide
  br i1 %last, label %exit, label %chunk
exit:
  ret i64 %total
}

)IR";
}

// Solo para AArch64 con DotProd. Cuatro acumuladores independientes, hasta
// 65536 pares por reducción i32. Para el resto se usa el mismo cálculo
// escalar que en la ruta portátil, sin lecturas fuera del intervalo.
inline std::string neon_dot() {
    std::ostringstream ir;
    ir << R"IR(declare <4 x i32> @llvm.aarch64.neon.sdot.v4i32.v16i8(<4 x i32>, <16 x i8>, <16 x i8>)
declare i32 @llvm.vector.reduce.add.v4i32(<4 x i32>)

define internal i64 @mx.dot.neon(ptr %a, ptr %b, i64 %n) "target-features"="+dotprod" {
entry:
  %whole = and i64 %n, -64
  %short = icmp eq i64 %whole, 0
  br i1 %short, label %tail, label %chunk
chunk:
  %start = phi i64 [ 0, %entry ], [ %end, %reduce ]
  %sum = phi i64 [ 0, %entry ], [ %total, %reduce ]
  %left = sub i64 %whole, %start
  %last = icmp ule i64 %left, 65536
  %count = select i1 %last, i64 %left, i64 65536
  %end = add i64 %start, %count
  br label %loop
loop:
  %i = phi i64 [ %start, %chunk ], [ %next, %loop ]
)IR";
    for (int k=0; k<4; ++k)
        ir << "  %u" << k << " = phi <4 x i32> [ zeroinitializer, %chunk ], [ %v" << k << ", %loop ]\n";
    for (int k=0; k<4; ++k) {
        ir << "  %idx" << k << " = add i64 %i, " << 16*k << '\n';
        for (char p : {'a','b'}) {
            ir << "  %ptr" << p << k << " = getelementptr i8, ptr %" << p << ", i64 %idx" << k << '\n'
               << "  %" << p << k << " = load <16 x i8>, ptr %ptr" << p << k << ", align 1\n";
        }
        ir << "  %v" << k << " = call <4 x i32> @llvm.aarch64.neon.sdot.v4i32.v16i8(<4 x i32> %u"
           << k << ", <16 x i8> %a" << k << ", <16 x i8> %b" << k << ")\n";
    }
    ir << R"IR(  %next = add i64 %i, 64
  %done = icmp eq i64 %next, %end
  br i1 %done, label %reduce, label %loop
reduce:
  %lo = add <4 x i32> %v0, %v1
  %hi = add <4 x i32> %v2, %v3
  %both = add <4 x i32> %lo, %hi
  %part = call i32 @llvm.vector.reduce.add.v4i32(<4 x i32> %both)
  %wide = sext i32 %part to i64
  %total = add i64 %sum, %wide
  br i1 %last, label %tail, label %chunk
tail:
  %prefix = phi i64 [ 0, %entry ], [ %total, %reduce ]
  %extra = and i64 %n, 63
  %p = getelementptr i8, ptr %a, i64 %whole
  %q = getelementptr i8, ptr %b, i64 %whole
  %r = call i64 @mx.dot(ptr %p, ptr %q, i64 %extra)
  %answer = add i64 %prefix, %r
  ret i64 %answer
}

)IR";
    return ir.str();
}

class Emitter {
    bool dotprod = false;
    using S = std::string;
    std::ostringstream out;
    unsigned serial = 0;
    bool terminated = false;

    static S slot(int i) { return "%r" + std::to_string(i); }
    S fresh() { return "v" + std::to_string(serial++); }
    S let(const S& expression) {
        const S name = "%" + fresh();
        out << "  " << name << " = " << expression << '\n';
        return name;
    }
    void block(const S& name) {
        if (!terminated) out << "  br label %" << name << '\n';
        out << name << ":\n";
        terminated = false;
    }
    void if_bad(const S& condition, const S& trap) {
        const S next = fresh();
        out << "  br i1 " << condition << ", label %" << trap << ", label %" << next
            << ((trap=="range_error" || trap=="division_error") ? ", !prof !0" : "") << '\n';
        terminated = true;
        block(next);
    }
    S address(const S& offset, const S& count) {
        // La resta modular y el control separado de offset evitan que
        // offset+count envuelva y una dirección inválida parezca legal.
        const S past = let("icmp ugt i64 " + offset + ", %size");
        const S space = let("sub i64 %size, " + offset);
        const S too_long = let("icmp ugt i64 " + count + ", " + space);
        if_bad(past, "range_error");
        if_bad(too_long, "range_error");
        return let("getelementptr i8, ptr %mem, i64 " + offset);
    }
    S narrow(const S& x, const S& type) {
        return type == "i64" ? x : let("trunc i64 " + x + " to " + type);
    }
    S widen(const S& x, const S& type) {
        return type == "i64" ? x : let("zext " + type + " " + x + " to i64");
    }

    void instruction(const Inst& ins) {
        const S& op = ins.op;
        const S label = "L" + std::to_string(ins.imm);
        if (op=="nop") return;
        if (op=="label") { block(label); return; }
        if (terminated) block(fresh());
        std::vector<S> a;
        for (int i : ins.args) a.push_back(let("load i64, ptr " + slot(i) + ", align 8"));
        if (op=="jmp" || op=="ret") {
            if (op=="jmp") out << "  br label %" << label << '\n';
            else out << "  ret i64 " << a.at(0) << '\n';
            terminated = true;
            return;
        }
        if (op=="jz") { if_bad(let("icmp eq i64 " + a.at(0) + ", 0"), label); return; }
        S v;
        if (op=="const") v=std::to_string(ins.imm);
        else if (op=="mov") v=a.at(0);
        else if (op=="size") v="%size";
        else if (op=="uniform_find") {
            const S fill=narrow(a.at(0),"i8");
            const S x=narrow(a.at(2),"i8");
            const S eq=let("icmp eq i8 "+fill+", "+x);
            v=let("select i1 "+eq+", i64 0, i64 "+a.at(1));
        } else if (op=="uniform_dot") {
            const S b=narrow(a.at(0),"i8");
            const S x=let("sext i8 "+b+" to i64");
            const S xx=let("mul i64 "+x+", "+x);
            v=let("mul i64 "+xx+", "+a.at(1));
        }
        else if (op=="neg") v=let("sub i64 0, " + a.at(0));
        else if (op=="~") v=let("xor i64 " + a.at(0) + ", -1");
        else if (op=="!") v=widen(let("icmp eq i64 " + a.at(0) + ", 0"), "i1");
        else if (op=="call") {
            S args="ptr %mem, i64 %size, ptr %err";
            for (const auto& arg : a) args += ", i64 " + arg;
            v=let("call i64 @mx_" + ins.callee + "(" + args + ")");
            const S err=let("load i64, ptr %err, align 1");
            if_bad(let("icmp ne i64 " + err + ", 0"), "propagate");
        } else if (op=="find8" || op=="fill8") {
            const S p=address(a.at(0), a.at(1));
            if (op=="find8") {
                v=let("call i64 @mx.find(ptr " + p + ", i64 " + a.at(1) + ", i64 " + a.at(2) + ")");
            } else {
                const S byte=narrow(a.at(2), "i8");
                out << "  call void @llvm.memset.p0.i64(ptr " << p << ", i8 " << byte
                    << ", i64 " << a.at(1) << ", i1 false)\n";
                return;
            }
        } else if (op=="copy" || op=="dot_i8") {
            const S p=address(a.at(0), a.at(2));
            const S q=address(a.at(1), a.at(2));
            if (op=="copy") {
                out << "  call void @llvm.memmove.p0.p0.i64(ptr " << p << ", ptr " << q
                    << ", i64 " << a.at(2) << ", i1 false)\n";
                return;
            }
            const S dot=dotprod?"@mx.dot.neon":"@mx.dot";
            v=let("call i64 " + dot + "(ptr " + p + ", ptr " + q + ", i64 " + a.at(2) + ")");
        } else if (op.rfind("load",0)==0 || op.rfind("store",0)==0 || op.rfind("bswap",0)==0) {
            const bool load=op.rfind("load",0)==0;
            const S bits=op.substr(load?4:5);
            if (bits!="8" && bits!="16" && bits!="32" && bits!="64")
                throw std::runtime_error("Ancho inválido en MXIR");
            const S type="i"+bits;
            if (op.rfind("bswap",0)==0) {
                const S arg=narrow(a.at(0), type);
                v=let("call "+type+" @llvm.bswap."+type+"("+type+" "+arg+")");
            } else {
                const S p=address(a.at(0), std::to_string(std::stoi(bits)/8));
                if (!load) {
                    const S value=narrow(a.at(1), type);
                    out << "  store " << type << " " << value << ", ptr " << p << ", align 1\n";
                    return;
                }
                v=let("load "+type+", ptr "+p+", align 1");
            }
            v=widen(v,type);
        } else if (op=="popcount") {
            v=let("call i64 @llvm.ctpop.i64(i64 "+a.at(0)+")");
        } else if (op=="clz" || op=="ctz") {
            const S fn=op=="clz"?"ctlz":"cttz";
            v=let("call i64 @llvm."+fn+".i64(i64 "+a.at(0)+", i1 false)");
        } else if (op=="rotl" || op=="rotr") {
            const S fn=op=="rotl"?"fshl":"fshr";
            v=let("call i64 @llvm."+fn+".i64(i64 "+a.at(0)+", i64 "+a.at(0)+", i64 "+a.at(1)+")");
        } else {
            if (a.size()!=2) throw std::runtime_error("Operación MXIR desconocida: "+op);
            if (op=="/" || op=="%") if_bad(let("icmp eq i64 "+a[1]+", 0"), "division_error");
            if (op=="<<" || op==">>") a[1]=let("and i64 "+a[1]+", 63");
            static const std::pair<const char*,const char*> binary[]={
                {"+","add"},{"-","sub"},{"*","mul"},{"/","udiv"},{"%","urem"},
                {"&","and"},{"|","or"},{"^","xor"},{"<<","shl"},{">>","lshr"},
                {"==","icmp eq"},{"!=","icmp ne"},{"<","icmp ult"},{"<=","icmp ule"},
                {">","icmp ugt"},{">=","icmp uge"}
            };
            for (auto [key, name] : binary) if (op==key) {
                v=let(S(name)+" i64 "+a[0]+", "+a[1]);
                if (name[0]=='i') v=widen(v,"i1");
                break;
            }
            if (v.empty()) throw std::runtime_error("Operación MXIR desconocida: "+op);
        }
        if (ins.dst>=0) out << "  store i64 " << v << ", ptr " << slot(ins.dst) << ", align 8\n";
    }

    void function(const Function& fn) {
        terminated=false;
        serial=0;
        out << "define i64 @mx_" << fn.name << "(ptr %mem, i64 %size, ptr %err";
        for (int i=0; i<fn.params; ++i) out << ", i64 %arg" << i;
        out << ") {\nentry:\n";
        // Las ranuras permanecen locales y LLVM puede promoverlas a SSA.
        for (int i=0; i<fn.regs; ++i) out << "  " << slot(i) << " = alloca i64, align 8\n";
        for (int i=0; i<fn.params; ++i)
            out << "  store i64 %arg" << i << ", ptr " << slot(i) << ", align 8\n";
        for (const auto& ins : fn.code) instruction(ins);
        if (!terminated) out << "  ret i64 0\n";
        out << R"IR(range_error:
  store i64 1, ptr %err, align 1
  ret i64 0
division_error:
  store i64 2, ptr %err, align 1
  ret i64 0
propagate:
  ret i64 0
}

)IR";
    }
public:
    // One emitter owns one output buffer and one namespace of register names.
    S body(const Function& fn,bool neon) {
        dotprod=neon;
        function(fn);
        return out.str();
    }
};

inline std::string helpers(bool find,bool dot,bool neon){
    std::string result=declarations();
    if(find)result+=find_helper();
    if(dot){
        result+=dot_helper();
        if(neon)result+=neon_dot();
    }
    return result;
}
inline const char* weights(){return "!0 = !{!\"branch_weights\", i32 1, i32 10000}\n";}

// Separate objects only need the ABI of their external callees. Never copy
// another function's implementation into a shard during assembly.
inline std::string shard(const Function& fn,const std::string& body,bool neon){
    bool find=false,dot=false;
    std::map<std::string,std::size_t> imports;
    for(auto& t:fn.code){
        find|=t.op=="find8";dot|=t.op=="dot_i8";
        if(t.op=="call")imports[t.callee]=t.args.size();
    }
    std::string out=helpers(find,dot,neon);
    for(auto& dep:imports){
        out+="declare i64 @mx_"+dep.first+"(ptr, i64, ptr";
        for(std::size_t j=0;j<dep.second;++j)out+=", i64";
        out+=")\n";
    }
    return out+body+weights();
}
inline std::string assemble(const Program& p,const std::vector<std::string>& bodies,bool neon){
    bool find=false,dot=false;
    for(auto& f:p.funcs)for(auto& t:f.code){
        find|=t.op=="find8";dot|=t.op=="dot_i8";
    }
    auto out=helpers(find,dot,neon);
    for(const auto& fragment:bodies)out+=fragment;
    out+=weights();
    return out;
}
} // namespace llvm_detail

// Sequential reference for clients of the original header API.
inline std::string emit_llvm(const Program& p, bool dotprod = false) {
    std::vector<std::string> bodies;
    for(const auto& f:p.funcs)bodies.push_back(llvm_detail::Emitter{}.body(f,dotprod));
    return llvm_detail::assemble(p,bodies,dotprod);
}
} // namespace mx
