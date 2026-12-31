// C++17. La prueba no depende de archivos externos ni de la arquitectura del anfitrión.
#include "parser.hpp"
#include "interpreter.hpp"
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using mx::U;
const std::string header = "backend system; ";
int accepted = 0, rejected = 0;

std::string function(const std::string& name, const std::string& body) {
    return "fn " + name + "() -> u64 { " + body + " } ";
}

std::string wrap(const std::string& body) {
    return header + function("main", body);
}

void invalid(const std::string& source, const std::string& reason = {}) {
    try {
        (void)mx::parse(source);
    } catch (const std::runtime_error& e) {
        const std::string diagnostic = e.what();
        if (diagnostic.find(':') == std::string::npos || diagnostic.find(reason) == std::string::npos)
            throw std::runtime_error("diagnóstico inesperado para " + source.substr(0, 80) + " — " + diagnostic);
        ++rejected;
        return;
    }
    throw std::runtime_error("aceptó fuente inválida " + source.substr(0, 100));
}

void run(const std::string& source, U expected, U expected_error = 0) {
    const auto p = mx::parse(source);
    std::vector<std::uint8_t> mem(64);
    U error = 0;
    const U result = mx::interpret(p, "main", {}, mem, error, 50000);
    if (result != expected || error != expected_error)
        throw std::runtime_error("evaluación incorrecta de " + source.substr(0, 100));
    ++accepted;
}

std::string chain(int count, bool cycle = false) {
    std::string s = header;
    for (int i = 0; i < count; ++i) {
        const std::string next = (i + 1 < count) ? "f" + std::to_string(i+1) + "()"
                                                : (cycle ? "main()" : "42");
        s += function(i ? "f" + std::to_string(i) : "main", "return " + next + ";");
    }
    return s;
}

void expressions() {
    run("# MX\r\nbackend system; // prueba\nfn main() -> u64 { return 0xFF + 0b101; }", 260);
    run(wrap("return 1 + 2 * 3 << 2;"), 28);
    run(wrap("return 1 - 2 - 3;"), U(-4));
    run(wrap("return (9 - 2) * (10 / 3) % 11;"), 10);
    run(wrap("return 1 | 2 & 3 ^ 0b100;"), 7);
    run(wrap("return 0XffffFFFFffffFFFF + 1;"), 0);
    run(wrap("return 18446744073709551615;"), ~U(0));
    run(wrap("return ~(-!0);"), 0);
    run(wrap("return -1 > (1 << 63);"), 1);
    run(wrap("return 1 != 2 < 3;"), 0);
    run(wrap("return 1 == 2 >= 3;"), 0);
    run(wrap("return 1 <= 0 == !1;"), 1);
    run(wrap("return 3 << 65 >> 1;"), 3);
    run(wrap("return popcount(rotl(0xff, 2)) + clz(0) + ctz(rotr(2, 1));"), 72);
    run(wrap("store8(0, 3); store16(1, 0x1234); store32(3, 0x23456789); "
             "store64(7, 1); return load8(0) + bswap16(load16(1)) + bswap32(load32(3)) + "
             "bswap64(load64(7));"), 3ULL + 0x3412 + 0x89674523ULL + (1ULL << 56));
    run(wrap("fill8(0, 3, 0xff); copy(1, 0, 3); store8(4, 2); "
             "return dot_i8(0, 2, 3) + find8(0, size(), 2);"), 4);
    run(wrap("load8(99); return 1/0;"), 0, 1);
    run(wrap("return f(1/0, load8(99));") + "fn f(a:u64,b:u64)->u64 {return a+b;}", 0, 2);
}

void control_flow() {
    run(wrap("var k = 5; let j = k; k=6; return j;"), 5);
    run(wrap("reg x: u64 = 6; if x { let x: u64 = x+1; return x; } else {return 66;}"), 7);
    run(wrap("var y=6; if !y { y=3; } else if y<2 { y=7; } else { y=4; } return y;"), 4);
    run(wrap("var i = 8; while i { i=i-1; } return i;"), 0);
    run(wrap("var i = 8; while i { if i==5 {return i;} i=i-1; } return 0;"), 5);
    run(wrap("store8(0,4); while load8(0)<100 { store8(0, load8(0)+1); } return load8(0);"), 100);
    run(wrap("let i=0; while i {return 1;} return 0;"), 0);
    run(wrap("var i=0; var r=0; while i<5 {var j=i; while j {j=j-1; r=r+1;} i=i+1;} return r;"), 10);
    run(wrap("return f(1)+f(2)*10;")+
        "fn f(x:u64)->u64 { let t=load8(0); store8(0,x); return t; }", 10);
    run(wrap("write(1); return read();")+
        "fn read()->u64 {return load8(0);} fn write(a:u64)->u64 {store8(0,a); return 0;}", 1);
}

void diagnostics() {
    invalid("");
    invalid("backend system;");
    invalid("backend compact; fn main()->u64{return 0;}");
    invalid("backend system; fn foo()->u64 {");
    invalid("backend system; fn foo(n)->u64 {return n;}");
    invalid("backend system; fn foo(n:u32)->u64 {return n;}");
    invalid("backend system; fn foo(n:u64)->u32 {return n;}");
    invalid("backend system; fn foo(n:u64,n:u64)->u64 {return n;}");
    invalid("backend system; fn foo(n:u64)->u64 {n=2;return n;}");
    invalid("backend system; fn foo(n:u64)->u64 {let n=1;return n;}");
    invalid("backend system; fn load8()->u64 {return 0;}");
    invalid("backend system; fn 7foo()->u64 {return 0;}");
    invalid("backend system;\r\nfn foo()->u64 {\r\n   @\r\n}", "3:4");
    invalid(wrap("return 1;") + function("main", "return 2;"));
    invalid(wrap("return foo(1);") + function("foo", "return 1;"));
    invalid(wrap("return 0;") + function("unused", "return unused();"), "recursiva");
    invalid(wrap("return 0;") + std::string(1, '\0'));
    for (auto name : {"x;return", "x@global", "x.%0", "x\"y", "x\\y", "x)", "f]=", "fn", "a-b"})
        invalid(header + function(name, "return 1;"));
    for (auto body : {
        "", "return;", "return z;", "return f(0);", "let x=3; x=4; return x;", "var x; return x;",
        "if 1 {return 0;}", "while 1 {return 0;}", "return store8(0,2);", "return copy(0,0,1);",
        "return fill8(0,1,2);", "store8(1); return 0;", "return size(0);", "return 2; return 3;",
        "if 0 {return 1;} else {return 2;} return 3;", "let fn=1; return fn;", "let x=x; return 1;",
        "let t=1; let t=2; return t;", "if 1 {let x=0;} return x;", "return 18446744073709551616;",
        "return 0x10000000000000000;", "return 0x;", "return 0B2;", "return 3z;", "return !;",
        "return load8(1,2);", "return main();", "return 1 && 2;", "return 1 || 2;", "return 0x11zz;",
        "return main(,);", "return ((5);",
    }) {
        invalid(wrap(body));
    }
}

void limits() {
    run(chain(32), 42);
    invalid(chain(33), "32 llamadas");
    invalid(chain(2, true), "recursiva");
    invalid(wrap("return " + std::string(129, '!') + "0;"), "anidamiento");
    run(wrap("return " + std::string(127, '!') + "0;"), 1);
    invalid(wrap("return 1;") + std::string(1048577,' '), "1 MiB");
    invalid(wrap("return " + std::string(131072, '!') + "1;"), "tokens");
    invalid(header + function(std::string(129,'q'), "return 0;"), "demasiado largo");

    std::string args, params;
    for (int n=0; n<16; ++n) {
        args += (n ? "," : "") + std::to_string(n);
        params += std::string(n ? "," : "") + "p" + std::to_string(n) + ":u64";
    }
    const std::string target = "fn many(" + params + ")->u64{return p15;}";
    run(wrap("return many(" + args + ");") + target, 15);
    invalid(wrap("return many(" + args + ",0);") + target, "16 argumentos");
    invalid(header + "fn many(" + params + ",x:u64)->u64{return x;}", "16 parámetros");

    std::string vars;
    for (int i=0; i<512; ++i) vars += "var a" + std::to_string(i) + "=0;";
    run(wrap(vars+"return a511;"), 0);
    invalid(wrap(vars+"return 1;"), "1024 registros");

    std::string funcs = wrap("return 0;");
    for (int i=1; i<128; ++i) funcs += function("f" + std::to_string(i), "return 0;");
    run(funcs, 0);
    invalid(funcs+function("one_more", "return 0;"), "128 funciones");

    std::string chain_body = "var x=1;";
    for (int i=0; i<4093; ++i) chain_body += "x=x;";
    run(wrap(chain_body+"return x;"), 1);
    invalid(wrap(chain_body+"x=x;return x;"), "4096 instrucciones");
    std::string many_branches = "var x=1;";
    for (int i=0; i<2046; ++i) many_branches += "if x {}";
    std::string module = header;
    for (int i=0; i<9; ++i) module += function("f" + std::to_string(i), many_branches+"return x;");
    invalid(module, "32768 instrucciones");
}
} // namespace

int main() try {
    expressions();
    control_flow();
    diagnostics();
    limits();
    std::cout << "MX_SYNTAX_PASS accepted=" << accepted << " rejected=" << rejected
              << " total=" << (accepted + rejected) << "\n";
} catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 1;
}
