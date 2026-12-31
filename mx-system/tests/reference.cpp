// Differential MXIR tests. Reproducible on any C++17 host, without LLVM.
#include "parser.hpp"
#include "optimizer.hpp"
#include "interpreter.hpp"
#include <cstring>
#include <iostream>
#include <random>

namespace {
using mx::U;
using Bytes = std::vector<std::uint8_t>;
constexpr U seed = 73016032;
std::mt19937_64 rng(seed);
std::size_t comparisons = 0, programs = 0, answers = 0;

struct Outcome {
    U value, error;
    Bytes mem;
    bool operator==(const Outcome& other) const {
        return value == other.value && error == other.error && mem == other.mem;
    }
};

struct Test {
    std::string source;
    mx::Program original, optimized;
    mx::opt::Stats stats;
    explicit Test(const std::string& body)
        : source("backend system; " + body), original(mx::parse(source)),
          optimized(original), stats(mx::optimize(optimized)) {
        ++programs;
    }
    Outcome run(const std::vector<U>& args = {}, const Bytes& mem = {}) const {
        auto eval = [&](const mx::Program& p) {
            Outcome out{0, 0, mem};
            out.value = mx::interpret(p, "run", args, out.mem, out.error, 50000);
            return out;
        };
        ++comparisons;
        const auto a = eval(original), b = eval(optimized);
        if (!(a == b))
            throw std::runtime_error("Optimization changed the result, trap or memory: " + source);
        return a;
    }
    void expect(const std::vector<U>& args, const Bytes& mem, const Outcome& expected) const {
        const auto actual = run(args, mem);
        if (!(actual == expected)) throw std::runtime_error("Unexpected result: " + source);
        ++answers;
    }
};

void exact_cases() {
    const Bytes initial{1,2,3,4,5,6,7,8,9};
    Test("fn run() -> u64 { store32(1,0xabcdef7890); return load16(2); }")
        .expect({}, initial, {0xef78, 0, {1,0x90,0x78,0xef,0xcd,6,7,8,9}});
    Test("fn run() -> u64 { store64(0,~0); return load64(0); }")
        .expect({}, Bytes(8), {~U(0), 0, Bytes(8, 255)});
    Test("fn run() -> u64 { return dot_i8(0,3,3); }")
        .expect({}, {128,255,127,127,128,255}, {U(-16255),0,{128,255,127,127,128,255}});
    Test("fn run() -> u64 { return ctz(0) + clz(0) + popcount(~0); }")
        .expect({}, {}, {192,0,{}});
    Test("fn run(x:u64)->u64 { return rotl(rotr(x,65),1) + (1 << 64); }")
        .expect({~U(0)}, {}, {0,0,{}});
    Test("fn run()->u64 { fill8(0,0,1); copy(0,0,0); return find8(0,0,2) + dot_i8(0,0,0); }")
        .expect({}, {}, {0,0,{}});
    Test("fn run()->u64 { reg i = 0; var sum = 0; while i < size() {"
         "let old = sum; sum = sum + 1; if i & 1 {sum = old + load8(i);} i = i + 1;} return sum; }")
        .expect({}, initial, {25,0,initial});
    Test("fn run()->u64 { return write(5)*10 + write(9); }"
         "fn write(x:u64)->u64 { let old = load8(0); store8(0,x); return old; }")
        .expect({}, {2}, {25,0,{9}});
    // The left operand traps before a side effect in the right operand.
    Test("fn run()->u64 { return load8(size()) + write(); }"
         "fn write()->u64 { store8(0,1); return 1; }")
        .expect({}, {2}, {0,1,{2}});

    for (const std::string op : {"load16(8)", "load8(~0)", "store64(2,42)", "fill8(8,2,4)",
                                 "copy(1,8,2)", "copy(8,1,2)", "dot_i8(0,8,2)", "find8(10,0,0)"})
        Test("fn run()->u64 { " + op + "; return 99; }").expect({}, initial, {0,1,initial});
    for (const std::string op : {"1 / 0", "1 % 0", "(1 / 0) * 0", "1 / (x - x)"})
        Test("fn run(x:u64)->u64 { let dead = " + op + "; return 99; }")
            .expect({123}, initial, {0,2,initial});
    Test("fn run()->u64 { store8(0,7); fail(); store8(0,9); return 99; }"
         "fn fail()->u64 { return 1 / 0; }").expect({}, {3}, {0,2,{7}});

    Test reverse("fn run(x:u64)->u64 { return ((x & 255)<<8) | ((x>>8)&255); }");
    if (!reverse.stats.permutations) throw std::runtime_error("Missing byte permutation");
    reverse.expect({0xdead1234}, {}, {0x3412,0,{}});
    Test narrow("fn run(x:u64)->u64 { return bswap16(bswap16(x)) | (bswap32(bswap32(x)) << 32); }");
    narrow.expect({0xfeedcafe12345678}, {}, {0x1234567800005678,0,{}});
    Test fill("fn run(n:u64)->u64 { fill8(1,n,259); return find8(1,n,4); }");
    if (!fill.stats.background) throw std::runtime_error("Missing fill/search reduction");
    fill.expect({8}, initial, {8,0,{1,3,3,3,3,3,3,3,3}});
    fill.expect({9}, initial, {0,1,initial});
    Test("fn run(x:u64)->u64 { fill8(0,size(),x); return find8(0,size(),x); }")
        .expect({257}, initial, {0,0,Bytes(9,1)});
    for (const std::string change : {"store8(2,7);", "copy(2,5,1);", "write();"}) {
        Test("fn run()->u64 { fill8(0,5,0); " + change + "return find8(0,5,7); }"
             "fn write()->u64 { store8(2,7); return 0; }")
            .expect({}, {1,2,3,4,5,7}, {2,0,{0,0,7,0,0,7}});
    }
}

void budgets() {
    for (const std::string body : {"while 1 { }", "fill8(0,64,3);"}) {
        Test t("fn run() -> u64 { " + body + " return 99; }");
        for (const auto* p : {&t.original, &t.optimized}) {
            U err = 0;
            Bytes mem(64, 5);
            const U value = mx::interpret(*p, "run", {}, mem, err, 32);
            if (value || err != 3 || mem != Bytes(64,5))
                throw std::runtime_error("Incorrect budget handling");
        }
    }
}

// All aliases and overlaps in small buffers, including invalid spans.
void overlap() {
    Test t("fn run(a:u64,b:u64,n:u64)->u64 { copy(a,b,n); return size(); }");
    for (U n = 0; n <= 12; ++n) {
        Bytes initial(n);
        for (auto& x : initial) x = std::uint8_t(rng());
        for (U dst = 0; dst <= n+1; ++dst)
            for (U src = 0; src <= n+1; ++src)
                for (U count = 0; count <= n+1; ++count) {
                    auto expected = initial;
                    bool valid = dst+count <= n && src+count <= n;
                    if (valid && count)
                        std::memmove(expected.data()+dst, expected.data()+src, count);
                    t.expect({dst,src,count}, initial, {valid ? n : U(0), U(!valid), expected});
                }
    }
}

std::string expr(unsigned depth) {
    static const char* leaves[] = {"a","b","0","1","v","63","64","65","~0","255","0xabcd","i"};
    static const char* unary[] = {"bswap16","bswap32","bswap64","ctz","clz","popcount","~","-","!"};
    static const char* binary[] = {"+","-","*","&","|","^","<<",">>",">","<","==","!=","%","/","<=",">="};
    if (depth == 0 || rng()%6 == 0) return leaves[rng()%12];
    const auto kind = rng()%6;
    const auto x = expr(depth-1);
    if (kind == 0) return std::string(unary[rng()%9]) + "(" + x + ")";
    const auto y = expr(depth-1);
    if (kind == 1) return std::string(rng()%2 ? "rotl(" : "rotr(") + x + "," + y + ")";
    return "(" + x + " " + binary[rng()%16] + " " + y + ")";
}

void generated() {
    for (unsigned k = 0; k < 2048; ++k) {
        const auto lhs = expr(4);
        const auto rhs = expr(3);
        Test t("fn run(a:u64,b:u64)->u64 { var v=a; reg i=0; while i<4 {"
               "let old=v; v=" + lhs + "; if (b >> i) & 1 { v=v ^ old; } else { v=" + rhs +
               "; } store8(i,v); i=i+1; } return bswap64(bswap64(v)) ^ load32(0); }");
        t.run({0,0}, Bytes(4));
        t.run({~U(0),~U(0)}, Bytes(4));
        for (unsigned i = 0; i < 24; ++i) t.run({rng(),rng()}, Bytes(4));
    }
}
} // namespace

int main() try {
    exact_cases();
    Test event("fn run(a:u64,n:u64,x:u64,y:u64)->u64 { fill8(a,n,x); let k=find8(a,n,y); return (k<<32) | dot_i8(a,a,n); }");
    if(event.stats.background!=2) throw std::runtime_error("missing uniform rewrites");
    for(U x=0; x<256; ++x) {
        const U q = x<128?x:256-x;
        event.expect({0,37,x,x+256},Bytes(37),{37*q*q,0,Bytes(37,std::uint8_t(x))});
        event.expect({0,37,x,x+1},Bytes(37),{(37ULL<<32)+37*q*q,0,Bytes(37,std::uint8_t(x))});
    }
    Test writes("fn run(a:u64,n:u64)->u64 { fill8(a,n,0); store8(a,1); return dot_i8(a,a,n); }");
    writes.expect({0,4},Bytes(4),{1,0,{1,0,0,0}});
    if(writes.stats.background) throw std::runtime_error("stale uniform rewrite");
    budgets();
    overlap();
    generated();
    std::cout << "MXIR_REFERENCE_PASS seed=" << seed << " programs=" << programs
              << " differential=" << comparisons << " expected=" << answers << '\n';
} catch (const std::exception& e) {
    std::cerr << "MXIR_REFERENCE_FAIL seed=" << seed << " case=" << comparisons
              << " reason=" << e.what() << '\n';
    return 1;
}
