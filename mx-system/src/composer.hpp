#pragma once
#include "ir.hpp"
#include <algorithm>
#include <iterator>
#include <optional>
#include <utility>
#include <vector>

// Composición de transiciones afines de MXIR. El contador tiene paso unitario
// hacia un límite invariante. La otra variable externa sigue x' = a*x + b.
// En este dominio la composición es exacta con la aritmética u64 de MX.
namespace mx::laplace {
namespace detail {

// Especialización de Laplace para una variable. La matriz homogénea
// [[a,b],[0,1]] solo necesita dos coeficientes. Componer T después de R
// da (a*R.a, a*R.b+b). La aritmética u64 mantiene el desborde de MX.
inline std::pair<U,U> scalar_power(U a,U b,U n) noexcept {
    if (!n) return {1,0};
    if (!a) return {0,b};
    if (a==1) return {1,n*b};
    U factor=1,bias=0;
    while (n) {
        if (n&1) {
            bias=a*bias+b;
            factor=a*factor;
        }
        n>>=1;
        if (n) {
            b=a*b+b;
            a*=a;
        }
    }
    return {factor,bias};
}

struct Affine {
    // Registros de los dos coeficientes, independientes de x y del contador.
    int a=-1, b=-1;
    bool valid() const { return a>=0 && b>=0; }
};

struct Builder {
    int regs, line;
    U next_label;
    std::vector<Inst> code;
    int put(std::string op, int dst, std::vector<int> args={}, U imm=0) {
        code.push_back({std::move(op),dst,std::move(args),imm,{},line});
        return dst;
    }
    int constant(U n) { return put("const",regs++,{},n); }
    int temp(const std::string& op, int x, int y) { return put(op,regs++,{x,y}); }
};

// Propagar solo en el bloque de entrada del bucle. Al encontrar una unión
// se descartan los valores que podrían depender del camino de llegada.
inline void record(const Inst& t, std::vector<std::optional<U>>& constants) {
    if (t.dst<0) return;
    std::optional<U> v;
    if (t.op=="const") v=t.imm;
    else if (t.op=="mov") v=constants[t.args[0]];
    else if (t.args.size()==2) {
        auto a=constants[t.args[0]], b=constants[t.args[1]];
        if (a && b) {
            if(t.op=="+") v=*a+*b;
            if(t.op=="-") v=*a-*b;
            if(t.op=="*") v=(*a)*(*b);
            if(t.op=="<<") v=(*a)<<(*b&63);
        }
    }
    constants[t.dst]=v;
}

inline bool replace(Function& f,std::size_t head,std::size_t back,Builder& b,
                    U& next_label,std::size_t& resume) {
    if (b.regs>1024 || f.code.size()-(back+1-head)+b.code.size()>4096) return false;
    // Reutilizar el espacio de la región. Desplazar el sufijo como máximo
    // una vez y transferir los operandos sin volver a reservarlos.
    const auto old=back+1-head;
    const auto shared=std::min(old,b.code.size());
    std::move(b.code.begin(),b.code.begin()+shared,f.code.begin()+head);
    if (b.code.size()<old)
        f.code.erase(f.code.begin()+head+shared,f.code.begin()+back+1);
    else if (b.code.size()>old)
        f.code.insert(f.code.begin()+back+1,std::make_move_iterator(b.code.begin()+shared),
                      std::make_move_iterator(b.code.end()));
    f.regs=b.regs;
    next_label=b.next_label;
    resume=head+b.code.size();
    return true;
}

// Misma forma MXIR para la ley directa y para la deducción general.
// Los coeficientes 0 y 1 comparten los registros iniciales del constructor.
inline void emit_power(Builder& b,int zero,int one,int state,U scale,U offset) {
    const auto coeff=[&](U k) { return k==0?zero:k==1?one:b.constant(k); };
    const int factor=coeff(scale), bias=coeff(offset);
    int y=scale==0?zero:scale==1?state:b.temp("*",factor,state);
    if (offset) y=y==zero?bias:b.temp("+",y,bias);
    if (y!=state) b.put("mov",state,{y});
}

// Forma directa del while: límites literales, una asignación afín a una
// variable y avance unitario. El parser asigna registros consecutivos a los
// temporales de una expresión, inaccesibles fuera de ella. Si el cuerpo no
// cumple esta forma, se conserva el análisis general de dependencias.
struct LiteralLoop {
    int counter,limit,state;
    U scale,offset;
};
inline std::optional<LiteralLoop> literal_loop(const Function& f,std::size_t head,
                                               std::size_t jump,std::size_t back) {
    if (jump!=head+3 || back<jump+5 || back-head>96) return {};
    const auto& code=f.code;
    const auto& bound=code[head+1];
    const auto& cmp=code[head+2];
    const auto& assign=code[back-4];
    const auto& unit=code[back-3];
    const auto& step=code[back-2];
    const auto& inc=code[back-1];
    if (bound.op!="const" || (cmp.op!="<" && cmp.op!=">") ||
        cmp.dst!=code[jump].args[0] || assign.op!="mov" || inc.op!="mov" ||
        unit.op!="const" || unit.imm!=1 || inc.args[0]!=step.dst) return {};
    const int counter=inc.dst,limit=bound.dst,state=assign.dst;
    if (state==counter || state>=limit || counter>=limit) return {};
    const bool left=cmp.args[0]==counter && cmp.args[1]==limit;
    if (!left && (cmp.args[0]!=limit || cmp.args[1]!=counter)) return {};
    const bool up=left==(cmp.op=="<");
    if (step.op!=(up?"+":"-")) return {};
    if (!(step.args[0]==counter && step.args[1]==unit.dst) &&
        !(up && step.args[0]==unit.dst && step.args[1]==counter)) return {};

    // La última definición del contador debe venir de un literal del
    // mismo bloque básico. Una unión de control invalida esta garantía.
    std::size_t init=head;
    while (init && code[init-1].dst!=counter) {
        if (code[init-1].dst<0) return {};
        --init;
    }
    if (init<2 || code[init-1].op!="mov" || code[init-2].op!="const" ||
        code[init-1].args[0]!=code[init-2].dst) return {};
    const U start=code[init-2].imm;
    const U n=up ? (start<bound.imm?bound.imm-start:0) : (start>bound.imm?start-bound.imm:0);

    // Evaluar directamente las parejas (a,b) de cada expresión a*x+b.
    // La multiplicación solo se admite si un operando no depende de x.
    struct Law { U a,b; bool variable; };
    Law tmp[96];
    const int base=cmp.dst+1;
    int used=0;
    const auto get=[&](int reg,Law& out){
        if (reg==state) out={1,0,true};
        else if (reg>=base && reg-base<used) out=tmp[reg-base];
        else return false;
        return true;
    };
    for (std::size_t i=jump+1;i<back-4;++i) {
        const auto& t=code[i];
        if (t.dst!=base+used) return {};
        Law a,b;
        if (t.op=="const") tmp[used]={0,t.imm,false};
        else if (t.args.empty() || !get(t.args[0],a)) return {};
        else if (t.op=="neg") tmp[used]={U(0)-a.a,U(0)-a.b,a.variable};
        else if (t.args.size()!=2 || !get(t.args[1],b)) return {};
        else if (t.op=="+") tmp[used]={a.a+b.a,a.b+b.b,a.variable||b.variable};
        else if (t.op=="-") tmp[used]={a.a-b.a,a.b-b.b,a.variable||b.variable};
        else if (t.op=="*" && !(a.variable && b.variable))
            tmp[used]={a.a*b.b+b.a*a.b,a.b*b.b,a.variable||b.variable};
        else return {};
        ++used;
    }
    Law result;
    if (!get(assign.args[0],result)) return {};
    const auto [scale,offset]=scalar_power(result.a,result.b,n);
    return LiteralLoop{counter,limit,state,scale,offset};
}

// El parser de MX genera la cabecera y la salida del while con etiquetas
// distintas. Un cuerpo con una sola entrada y una sola salida es requisito.
inline bool rewrite(Function& f, std::size_t head, std::size_t jump,
                    std::size_t back, U& next_label, std::size_t& resume) {
    const auto& code=f.code;
    const auto& test=code[jump];
    if (test.args.size()!=1 || back+1>=code.size() ||
        code[back+1].op!="label" || test.imm!=code[back+1].imm ||
        code[back].imm!=code[head].imm) return false;
    if (auto fixed=literal_loop(f,head,jump,back)) {
        Builder b{f.regs,code[head].line,next_label,{}};
        b.code.reserve(8);
        const int zero=b.constant(0), one=b.constant(1);
        emit_power(b,zero,one,fixed->state,fixed->scale,fixed->offset);
        b.put("mov",fixed->counter,{fixed->limit});
        return replace(f,jump+1,back,b,next_label,resume);
    }
    std::vector<bool> external(f.regs), observable(f.regs), changed(f.regs);
    for (int i=0;i<f.params;i++) external[i]=true;
    for (std::size_t i=0;i<code.size();++i) {
        const auto& t=code[i];
        if (i!=back && (t.op=="jmp" || t.op=="jz") && t.imm==code[head].imm)
            return false;
        if (i<head && t.dst>=0) external[t.dst]=true;
        if (i<head || i>back) for (int r:t.args) observable[r]=true;
    }
    for (std::size_t i=head+1;i<back;i++) {
        if (i==jump) continue;
        const auto& t=code[i];
        if (t.dst<0) return false;
        if (external[t.dst]) {
            if (i<jump || t.op!="mov") return false;
            changed[t.dst]=true;
        } else if (observable[t.dst]) return false;
    }
    if (std::count(changed.begin(),changed.end(),true)!=2) return false;
    int counter=-1, limit=-1;
    bool up=false;
    const auto& cmp=code[jump-1];
    if (jump==head+1) {
        counter=test.args[0]; // while i
        if (!changed[counter]) return false;
    } else {
        if ((cmp.op!="<" && cmp.op!=">" && cmp.op!="!=") ||
            cmp.args.size()!=2 || cmp.dst!=test.args[0]) return false;
        int l=cmp.args[0], r=cmp.args[1];
        if (changed[l]==changed[r]) return false;
        counter=changed[l]?l:r;
        limit=changed[l]?r:l;
        bool zero=false;
        for (std::size_t i=head+1;i+1<jump;i++) {
            if (code[i].op!="const") return false;
            if (code[i].dst==limit) zero=code[i].imm==0;
        }
        if (cmp.op=="!=" && !zero) return false;
        up=cmp.op=="<" ? changed[l] : cmp.op==">" && changed[r];
    }
    int state=-1;
    for (int i=0;i<f.regs;i++) if (changed[i] && i!=counter) state=i;
    if (state<0) return false;

    Builder b{f.regs,code[head].line,next_label,{}};
    // Mantener la prueba inicial: si no hay vueltas, ni siquiera se cambia i.
    b.code.reserve(back+1-head+16);
    b.code.assign(code.begin()+head,code.begin()+jump+1);
    const int zero=b.constant(0), one=b.constant(1);
    const auto prefix=b.code.size();
    if (limit<0) limit=zero;
    const auto product=[&](int x,int y) {
        if (x==zero || y==zero) return zero;
        if (x==one || y==one) return x==one?y:x;
        return b.temp("*",x,y);
    };
    const auto add=[&](const std::string& op,int x,int y) {
        if (y==zero) return x;
        if (x==zero && op=="+") return y;
        return b.temp(op,x,y);
    };
    std::vector<Affine> values(f.regs);
    for (int r=0;r<f.regs;r++) if (external[r] && !changed[r]) values[r]={zero,r};
    values[state]={one,zero};
    bool stepped=false;
    for (std::size_t i=jump+1;i<back;i++) {
        const auto& t=code[i];
        int d=t.dst;
        if (d==counter) return false; // solo se admite en la pareja de abajo
        if (t.op=="const") {
            values[d]={zero,t.imm==0?zero:t.imm==1?one:b.constant(t.imm)};
            continue;
        }
        if (t.args.empty()) return false;
        Affine x=values[t.args[0]];
        if (t.op=="mov") {
            if (!x.valid()) return false;
            values[d]=x;
            continue;
        }
        if (t.op=="neg") {
            if (!x.valid()) return false;
            values[d]={add("-",zero,x.a),add("-",zero,x.b)};
            continue;
        }
        if (t.args.size()!=2) return false;
        Affine y=values[t.args[1]];
        if (t.args[0]==counter || t.args[1]==counter) {
            // Su única lectura en el cuerpo debe alimentar i = i +/- 1.
            if (stepped || i+1>=back || t.op!=(up?"+":"-")) return false;
            if (t.args[0]!=counter && !up) return false;
            Affine step=t.args[0]==counter?y:x;
            const auto& set=code[i+1];
            if (step.a!=zero || step.b!=one || set.op!="mov" ||
                set.dst!=counter || set.args.size()!=1 || set.args[0]!=d) return false;
            ++i;
            stepped=true;
            continue;
        }
        if (!x.valid() || !y.valid()) return false;
        if (t.op=="+" || t.op=="-")
            values[d]={add(t.op,x.a,y.a),add(t.op,x.b,y.b)};
        else if (t.op=="*") {
            // El término cuadrático debe ser cero por construcción.
            if (x.a!=zero && y.a!=zero) return false;
            if (x.a==zero) std::swap(x,y);
            values[d]={product(x.a,y.b),product(x.b,y.b)};
        } else return false;
    }
    if (!stepped) return false;
    const auto law=values[state];
    std::vector<std::optional<U>> constants(b.regs);
    std::size_t start=head;
    while(start>0) {
        const auto& op=code[start-1].op;
        if (op=="label" || op=="jmp" || op=="jz" || op=="ret") break;
        --start;
    }
    for (std::size_t i=start; i<head; ++i) record(code[i],constants);
    for (const auto& t:b.code) record(t,constants);
    const auto a=constants[law.a], c=constants[law.b];
    const auto init=constants[counter], bound=constants[limit];
    const auto iterations=[&] {
        return up?b.temp("-",limit,counter):b.temp("-",counter,limit);
    };
    if (a && c && init && bound) {
        // Laplace resuelve los coeficientes en el compilador. Descartamos
        // su cálculo temporal y conservamos la prueba inicial, el 0 y el 1.
        const U n=up ? (*init<*bound?*bound-*init:0) : (*init>*bound?*init-*bound:0);
        b.code.resize(prefix);
        b.regs=one+1;
        const auto [scale,offset]=scalar_power(*a,*c,n);
        emit_power(b,zero,one,state,scale,offset);
    } else if (a==U(1)) {
        // Traslación: x + n*b, válida incluso si la suma desborda.
        int sum=add("+",state,product(iterations(),law.b));
        if (sum!=state) b.put("mov",state,{sum});
    } else if (a==U(0)) {
        b.put("mov",state,{law.b});
    } else {
        // Cuadrado de la transformación T(x)=p*x+q:
        // T(T(x))=(p*p)*x+(p*q+q). No se divide por p-1.
        const U again=b.next_label++, skip=b.next_label++, done=b.next_label++;
        const int times=iterations();
        const int p=b.put("mov",b.regs++,{law.a});
        const int q=b.put("mov",b.regs++,{law.b});
        b.put("label",-1,{},again);
        b.put("jz",-1,{b.temp("&",times,one)},skip);
        const int next=b.temp("+",b.temp("*",p,state),q);
        b.put("mov",state,{next});
        b.put("label",-1,{},skip);
        b.put("mov",times,{b.temp(">>",times,one)});
        b.put("jz",-1,{times},done);
        const int shift=b.temp("+",b.temp("*",p,q),q);
        b.put("mov",q,{shift});
        b.put("mov",p,{b.temp("*",p,p)});
        b.put("jmp",-1,{},again);
        b.put("label",-1,{},done);
    }
    b.put("mov",counter,{limit});
    return replace(f,head,back,b,next_label,resume);
}
} // namespace detail

// Solo MXIR validado por el parser. Cortar el análisis en el primer efecto,
// bifurcación interna o cuerpo fuera del presupuesto deja el bucle original.
inline unsigned compose(Function& f) {
    U label=0;
    for (const auto& t:f.code) if(t.op=="label") label=std::max(label,t.imm+1);
    if (!label) return 0;
    unsigned count=0;
    for (std::size_t i=0;i<f.code.size();) {
        if (f.code[i].op!="label") {++i;continue;}
        const auto end=std::min(f.code.size(),i+97);
        std::size_t jump=i+1;
        while (jump<end && f.code[jump].dst>=0) ++jump;
        if (jump==end || f.code[jump].op!="jz") {++i;continue;}
        std::size_t back=jump+1;
        while (back<end && f.code[back].dst>=0) ++back;
        std::size_t resume=i+1;
        if (back<end && f.code[back].op=="jmp" &&
            detail::rewrite(f,i,jump,back,label,resume)) ++count;
        i=resume;
    }
    return count;
}
} // namespace mx::laplace
