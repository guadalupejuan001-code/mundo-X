#include "arith.h"
#include "interpreter.hpp"
#include "parser.hpp"
#include <fstream>
#include <iostream>
#include <iterator>
#include <random>

namespace {
using mx::U;
using Bytes = std::vector<std::uint8_t>;
constexpr U seed = 73016172;
std::size_t cases = 0, range_traps = 0, arithmetic_traps = 0;

// Independent expected result. Shift counts are reduced before evaluation.
U expected(U op, U x, U y) {
    const U k = y % 64;
    switch (op) {
        case 0: return x + y;
        case 1: return x - y;
        case 2: return x * y;
        case 3: return y ? x / y : 0;
        case 4: return y ? x % y : 0;
        case 5: return x & y;
        case 6: return x | y;
        case 7: return x ^ y;
        case 8: return x << k;
        case 9: return x >> k;
        case 10: return k ? (x << k) | (x >> (64 - k)) : x;
        case 11: return k ? (x >> k) | (x << (64 - k)) : x;
        case 12: return x == y;
        case 13: return x != y;
        case 14: return x < y;
        case 15: return x <= y;
        case 16: return x > y;
        case 17: return x >= y;
        case 18: return U(0) - x;
        case 19: return ~x;
        case 20: return !x;
        case 21: return __builtin_popcountll(x);
        case 22: return x ? __builtin_clzll(x) : 64;
        case 23: return x ? __builtin_ctzll(x) : 64;
        case 24: return __builtin_bswap16(x);
        case 25: return __builtin_bswap32(x);
        case 26: return __builtin_bswap64(x);
        default: throw std::runtime_error("bad test case");
    }
}

template<class Fn, class... Args>
void check(const mx::Program& program, const char* name, Fn fn, U result, U error,
           const Bytes& expected_mem, Args... args) {
    ++cases;
    Bytes original{21,22,23}, native = original;
    U a = 0, b = 0;
    const U ir = mx::interpret(program, name, {U(args)...}, original, a);
    const U cpu = fn(native.data(), native.size(), &b, U(args)...);
    if (ir != result || cpu != result || a != error || b != error ||
        original != expected_mem || native != expected_mem) {
        std::cerr << name << " args";
        ((std::cerr << " " << U(args)), ...);
        std::cerr << " expected=" << result << "/" << error << " raw=" << ir << "/" << a
                  << " native=" << cpu << "/" << b << '\n';
        throw std::runtime_error("value, trap or memory mismatch");
    }
    range_traps += error == 1;
    arithmetic_traps += error == 2;
}

void pair_cases(const mx::Program& program, U x, U y) {
    const Bytes untouched{21,22,23};
    for (U op=0; op<27; ++op) {
        U err = (op == 3 || op == 4) && !y ? 2 : 0;
        check(program,"calc",mx_calc,expected(op,x,y),err,untouched,op,x,y);
    }
    check(program,"nested",mx_nested,y ? 99 : 0,y ? 0 : 2,
          y ? Bytes{10,11,12} : Bytes{10,11,23},x,y);
    if (x >= untouched.size()) check(program,"first",mx_first,0,1,untouched,x,y);
    else check(program,"first",mx_first,y ? untouched[x] + 8/y : 0,y ? 0 : 2,{21,11,23},x,y);
}
} // namespace

int main() try {
    std::ifstream f("tests/arith.mx");
    if (!f) throw std::runtime_error("tests/arith.mx");
    auto program = mx::parse(std::string(std::istreambuf_iterator<char>(f), {}));
    constexpr U high = U(1) << 63;
    const U edges[] = {0,1,2,3,7,8,15,16,31,32,63,64,65,127,128,255,256,high-1,high,high+1,~U(0)};
    for (U x: edges) for (U y: edges) pair_cases(program,x,y);
    std::mt19937_64 rng(seed);
    for (unsigned i=0; i<2048; ++i) {
        const U x = rng();
        const U y = i%17 == 0 ? 0 : rng();
        pair_cases(program,x,y);
    }
    std::cout << "MX_ARITH_PASS seed=" << seed << " cases=" << cases
              << " range_traps=" << range_traps << " arithmetic_traps=" << arithmetic_traps << '\n';
} catch (const std::exception& e) {
    std::cerr << "MX_ARITH_FAIL seed=" << seed << " case=" << cases << " " << e.what() << '\n';
    return 1;
}
