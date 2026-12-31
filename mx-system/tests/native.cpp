// Link the machine code generated from examples/vm.mx and examples/maquina.mx.
// Validate the C ABI, values, traps, and all memory bytes, including guard bytes.
#include "vm.h"
#include "maquina.h"
#include "parser.hpp"
#include "interpreter.hpp"
#include <algorithm>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <random>

namespace {
using mx::U;
using Bytes = std::vector<std::uint8_t>;
constexpr U seed = 73016111;
std::mt19937_64 rng(seed);
std::size_t calls = 0, differential = 0, traps = 0;

mx::Program read_source(const char* path) {
    std::ifstream f(path);
    if (!f) throw std::runtime_error(path);
    return mx::parse(std::string(std::istreambuf_iterator<char>(f), {}));
}

struct Result {
    U value, err;
    Bytes bytes;
};

template<class Fn, class... Args>
void check(const char* name, Fn fn, const Bytes& original, const Result& expected, Args... args) {
    // Always call the native function on an unaligned byte span.
    Bytes data(original.size()+2, 0xa5);
    std::copy(original.begin(), original.end(), data.begin()+1);
    U error = 0;
    ++calls;
    U got = fn(data.data()+1, U(original.size()), &error, U(args)...);
    if (got != expected.value || error != expected.err ||
        data.front() != 0xa5 || data.back() != 0xa5 ||
        !std::equal(data.begin()+1, data.end()-1, expected.bytes.begin(), expected.bytes.end()))
        throw std::runtime_error(std::string(name)+" value="+std::to_string(got)+
            " expected="+std::to_string(expected.value)+" trap="+std::to_string(error)+
            " expected_trap="+std::to_string(expected.err));
    traps += error != 0;
}

template<class Fn, class... Args>
void compare(const mx::Program& p, const char* name, Fn fn, const Bytes& original, Args... args) {
    Result ref{0,0,original};
    ref.value = mx::interpret(p,name,{U(args)...},ref.bytes,ref.err);
    if (ref.err == 3) throw std::runtime_error("unexpected budget exhaustion");
    check(name,fn,original,ref,args...);
    ++differential;
}

void word_tests() {
    for (U n=0; n<65536; ++n) {
        U error = 0;
        ++calls;
        if (mx_invertir16(nullptr,0,&error,n) != (n%256)*256+n/256 || error)
            throw std::runtime_error("invertir16 mismatch at "+std::to_string(n));
    }
    const Bytes b{0x12,0x34,0x56,0x78,0x9a,0xbc,0xde,0xf0};
    check("leer16",mx_leer16,b,{0xfeedcafebeefdef0ULL,0,b},6,0xfeedcafebeef0001ULL);
    check("leer32",mx_leer32,b,{0x12345678,0,b},0);
    check("guardar64",mx_guardar64,Bytes(8),{0,0,b},0,0x123456789abcdef0ULL);
    check("leer16",mx_leer16,b,{0,1,b},7,~U(0));
    check("leer32",mx_leer32,b,{0,1,b},~U(0));
    check("guardar64",mx_guardar64,b,{0,1,b},1,0);
    check("buscar",mx_buscar,b,{2,0,b},1,6,0x178);
    check("buscar",mx_buscar,b,{7,0,b},1,7,0);
    check("buscar",mx_buscar,b,{0,1,b},0,~U(0),0);
    check("comparar",mx_comparar,b,{0,0,b},0,1,~U(0)); // mismatch before any fault
    check("comparar",mx_comparar,b,{0,1,b},0,0,9);
    check("limpiar_y_buscar",mx_limpiar_y_buscar,b,{3,0,{0x12,0x34,0,0,0,0xbc,0xde,0xf0}},2,3);
    check("limpiar_y_buscar",mx_limpiar_y_buscar,b,{0,1,b},7,2);
    check("puntuar",mx_puntuar,b,{0,1,b},0,7,2);
    check("puntuar",mx_puntuar,b,{0,1,b},~U(0),0,0);
    check("mover",mx_mover,b,{0,1,b},0,1,8);
    check("mover",mx_mover,b,{0,1,b},1,0,8);
    // Zero-size ABI calls must permit a null memory base.
    U err = 0;
    calls += 4;
    if (mx_mover(nullptr,0,&err,0,0,0) || mx_buscar(nullptr,0,&err,0,0,1) ||
        mx_limpiar_y_buscar(nullptr,0,&err,0,0) || mx_puntuar(nullptr,0,&err,0,0,0) || err)
        throw std::runtime_error("empty memory");
}

void overlap() {
    const Bytes b{0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15};
    for (U i=0; i<=b.size(); ++i)
        for (U j=0; j<=b.size(); ++j)
            for (U n=0; n<=b.size()-std::max(i,j); ++n) {
                Bytes ref = b;
                if (n) std::memmove(ref.data()+i,ref.data()+j,n);
                check("mover",mx_mover,b,{n,0,ref},i,j,n);
            }
}

void long_dots() {
    for (U n : {0,1,63,64,65,65535,65536,65537,131071,131072,131073,1048577}) {
        Bytes b(2*n+1,128);
        // Both signs exceed i32 at the largest count. No saturating arithmetic.
        check("puntuar_positive",mx_puntuar,b,{16384*n,0,b},0,n+1,n);
        std::fill(b.begin()+n+1,b.end(),127);
        check("puntuar_negative",mx_puntuar,b,{U(0)-16256*n,0,b},0,n+1,n);
        for (auto& x:b) x=std::uint8_t(rng());
        const auto sb = [](int x) { return x>=128 ? x-256 : x; };
        std::int64_t ref = 0;
        for (U i=0; i<n; ++i) ref += sb(b[i])*sb(b[i+n+1]);
        check("puntuar_random",mx_puntuar,b,{U(ref),0,b},0,n+1,n);
    }
}

void machine(const mx::Program& p) {
    check("ejecutar",mx_ejecutar,{1,9,2,3,0,0},{12,0,{1,9,2,3,0,0}},0,3);
    check("ejecutar",mx_ejecutar,{1,1,5,2},{257,0,{1,1,5,2}},0,64);
    check("ejecutar",mx_ejecutar,{6,0},{256,0,{6,0}},0,5);
    check("ejecutar",mx_ejecutar,{0},{0,1,{0}},0,1);
    check("ejecutar",mx_ejecutar,{3,3},{0,1,{3,3}},0,1);
    check("ejecutar",mx_ejecutar,{4,3},{0,1,{4,3}},0,1);
    for (U x=0; x<256; ++x) {
        Bytes expected(25,42);
        Bytes code{1,std::uint8_t(x),2,1,3,24,4,24,0,0};
        std::copy(code.begin(),code.end(),expected.begin());
        expected[24]=std::uint8_t(x+1);
        check("demo",mx_demo,Bytes(25,42),{(x+1)%256,0,expected},x);
    }
    for (U n=0; n<=32; ++n) compare(p,"demo",mx_demo,Bytes(n,42),rng());
}

void random_cases(const mx::Program& vm, const mx::Program& machine_ir) {
    for (unsigned i=0; i<1024; ++i) {
        Bytes b(rng()%129);
        for (auto& x:b) x=std::uint8_t(rng());
        const U a=rng()%(b.size()+2), d=rng()%(b.size()+2);
        const U n=rng()%(b.size()+2), v=rng();
        compare(vm,"invertir16",mx_invertir16,b,v);
        compare(vm,"leer16",mx_leer16,b,a,v);
        compare(vm,"leer32",mx_leer32,b,a);
        compare(vm,"guardar64",mx_guardar64,b,a,v);
        compare(vm,"buscar",mx_buscar,b,a,n,v);
        compare(vm,"comparar",mx_comparar,b,a,d,n);
        compare(vm,"limpiar_y_buscar",mx_limpiar_y_buscar,b,a,n);
        compare(vm,"fondo_buscar",mx_fondo_buscar,b,a,n,v,v+256*(i%3)+(i&1));
        compare(vm,"energia",mx_energia,b,a,n,v);
        compare(vm,"excepcion",mx_excepcion,b,a,n,v);
        compare(vm,"mover",mx_mover,b,a,d,n);
        compare(vm,"puntuar",mx_puntuar,b,a,d,n);
        for (U j=0; j<b.size(); j+=2) b[j] %= 7;
        compare(machine_ir,"ejecutar",mx_ejecutar,b,0,i%64);
    }
}
} // namespace

int main() try {
    auto vm = read_source("examples/vm.mx");
    auto cpu = read_source("examples/maquina.mx");
    word_tests();
    overlap();
    long_dots();
    machine(cpu);
    random_cases(vm,cpu);
    std::cout << "MX_NATIVE_PASS seed=" << seed << " cases=" << calls
              << " raw_mxir_comparisons=" << differential << " expected_traps=" << traps
              << " exhaustive16=65536 max_dot=1048577\n";
} catch (const std::exception& e) {
    std::cerr << "MX_NATIVE_FAIL seed=" << seed << " case=" << calls << " " << e.what() << '\n';
    return 1;
}
