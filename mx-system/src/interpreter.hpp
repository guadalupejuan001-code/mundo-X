#pragma once
#include "ir.hpp"
#include "sparse.hpp"
#include <type_traits>
#include <cstddef>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace mx {

// Both modes share control flow, call frames and all scalar semantics.
// Dense mode charges one extra step per byte of the requested bulk span.
// Sparse mode charges run events instead. Both share fuel across calls.
namespace execution {
template<class Memory>
inline U run(const Program& p, const std::string& name, const std::vector<U>& args,
             Memory& mem, U& err, U budget) {
    constexpr bool sparse = std::is_same_v<Memory, SparseMemory>;
    err = 0;
    const auto trap = [&](U code) -> U { err = code; return 0; };
    const auto range = [&](U start, U count) {
        return start <= mem.size() && count <= mem.size() - start;
    };

    struct Body {
        const Function* fn;
        std::unordered_map<U, std::size_t> labels;
    };
    std::unordered_map<std::string, Body> bodies;
    for (const auto& fn : p.funcs) {
        if (fn.params < 0 || fn.regs < fn.params)
            throw std::runtime_error("MXIR: invalid register count in " + fn.name);
        Body body{&fn, {}};
        for (std::size_t i = 0; i < fn.code.size(); ++i) {
            const Inst& ins = fn.code[i];
            if (ins.op == "label" && !body.labels.emplace(ins.imm, i).second)
                throw std::runtime_error("MXIR: duplicate label in " + fn.name);
        }
        if (!bodies.emplace(fn.name, std::move(body)).second)
            throw std::runtime_error("MXIR: duplicate function " + fn.name);
    }

    // Use an explicit call stack. Never recurse on the host's C++ stack.
    struct Frame {
        const Body* body;
        std::vector<U> regs;
        std::size_t pc;
        int result;
    };
    std::vector<Frame> stack;
    const auto enter = [&](const std::string& callee, std::vector<U> values, int result) {
        const auto it = bodies.find(callee);
        if (it == bodies.end())
            throw std::runtime_error("MXIR: unknown function " + callee);
        const auto& fn = *it->second.fn;
        if (values.size() != std::size_t(fn.params))
            throw std::runtime_error("MXIR: wrong argument count for " + callee);
        // The frontend forbids recursive calls, including indirect cycles.
        if (stack.size() >= p.funcs.size())
            throw std::runtime_error("MXIR: recursive call");
        values.resize(std::size_t(fn.regs));
        stack.push_back({&it->second, std::move(values), 0, result});
    };
    enter(name, args, -1);

    while (!stack.empty()) {
        auto& frame = stack.back();
        const auto& fn = *frame.body->fn;
        if (frame.pc >= fn.code.size())
            throw std::runtime_error("MXIR: missing return in " + fn.name);
        if (budget == 0) return trap(3);
        --budget;
        const Inst& ins = fn.code[frame.pc++];
        const auto& op = ins.op;
        const auto invalid = [&]() -> std::runtime_error {
            return std::runtime_error("MXIR: invalid " + op + " in " + fn.name +
                                      " at line " + std::to_string(ins.line));
        };
        const auto reg = [&](int r) -> U& {
            if (r < 0 || std::size_t(r) >= frame.regs.size()) throw invalid();
            return frame.regs[std::size_t(r)];
        };
        const auto arg = [&](std::size_t n) -> U {
            if (n >= ins.args.size()) throw invalid();
            return reg(ins.args[n]);
        };
        if (op == "label" || op == "nop") continue;
        if (op == "jmp" || op == "jz") {
            if (op == "jmp" || arg(0) == 0) {
                const auto target = frame.body->labels.find(ins.imm);
                if (target == frame.body->labels.end()) throw invalid();
                frame.pc = target->second;
            }
            continue;
        }
        if (op == "call") {
            (void)reg(ins.dst);
            std::vector<U> values;
            values.reserve(ins.args.size());
            for (int r : ins.args) values.push_back(reg(r));
            enter(ins.callee, std::move(values), ins.dst);
            continue;
        }
        if (op == "ret") {
            const U value = arg(0);
            const int dest = frame.result;
            stack.pop_back();
            if (stack.empty()) return value;
            stack.back().regs[std::size_t(dest)] = value;
            continue;
        }
        if (op == "const" || op == "size") {
            reg(ins.dst) = op == "const" ? ins.imm : U(mem.size());
            continue;
        }

        const U a = arg(0);
        const auto width = [&](std::size_t prefix) -> unsigned {
            const auto suffix = op.substr(prefix);
            if (suffix == "8") return 1;
            if (suffix == "16") return 2;
            if (suffix == "32") return 4;
            if (suffix == "64") return 8;
            throw invalid();
        };
        if (op.compare(0, 4, "load") == 0 || op.compare(0, 5, "store") == 0) {
            const bool load = op.front() == 'l';
            const unsigned bytes = width(load ? 4 : 5);
            if (!range(a, bytes)) return trap(1);
            if (load) {
                U value = 0;
                for (unsigned i = 0; i < bytes; ++i)
                    value |= U(mem[a + i]) << (8 * i);
                reg(ins.dst) = value;
            } else if constexpr (sparse) {
                if (U e = mem.store(a,bytes,arg(1),budget)) return trap(e);
            } else {
                const U value = arg(1);
                for (unsigned i = 0; i < bytes; ++i)
                    mem[a + i] = std::uint8_t(value >> (8 * i));
            }
            continue;
        }
        if (op == "find8" || op == "fill8" || op == "copy" || op == "dot_i8") {
            const U b = arg(1), c = arg(2);
            const bool two = op == "copy" || op == "dot_i8";
            const U n = two ? c : b;
            if (!range(a, n) || (two && !range(b, n))) return trap(1);
            if constexpr (sparse) {
                U e;
                if (op=="find8") e=mem.find(a,n,std::uint8_t(c),budget,reg(ins.dst));
                else if (op=="fill8") e=mem.fill(a,n,std::uint8_t(c),budget);
                else if (op=="copy") e=mem.copy(a,b,n,budget);
                else e=mem.dot(a,b,n,budget,reg(ins.dst));
                if (e) return trap(e);
            } else {
                if (n > budget) return trap(3);
                budget -= n;
                if (op == "find8") {
                    U i = 0;
                    while (i < n && mem[a + i] != std::uint8_t(c)) ++i;
                    reg(ins.dst) = i;
                } else if (op == "fill8") {
                    for (U i = 0; i < n; ++i) mem[a + i] = std::uint8_t(c);
                } else if (op == "copy") {
                    if (a > b) {
                        for (U i = n; i > 0; --i) mem[a + i - 1] = mem[b + i - 1];
                    } else {
                        for (U i = 0; i < n; ++i) mem[a + i] = mem[b + i];
                    }
                } else {
                    const auto signed_byte = [](int x) { return x < 128 ? x : x - 256; };
                    U sum = 0;
                    for (U i = 0; i < n; ++i)
                        sum += U(signed_byte(mem[a + i]) * signed_byte(mem[b + i]));
                    reg(ins.dst) = sum;
                }
            }
            continue;
        }

        U value = 0;
        if (op == "uniform_find") value = ((a ^ arg(2)) & 255) ? arg(1) : 0;
        else if (op == "uniform_dot") {
            const int byte = int(a & 255);
            const int x = byte < 128 ? byte : byte - 256;
            value = U(x*x)*arg(1);
        }
        else if (op == "mov") value = a;
        else if (op == "neg") value = U(0) - a;
        else if (op == "~") value = ~a;
        else if (op == "!") value = !a;
        else if (op == "bswap16" || op == "bswap32" || op == "bswap64") {
            const unsigned bytes = width(5);
            for (unsigned i = 0; i < bytes; ++i)
                value = (value << 8) | ((a >> (i * 8)) & 255);
        } else if (op == "popcount") {
            for (U x = a; x; x &= x - 1) ++value;
        } else if (op == "clz" || op == "ctz") {
            const bool leading = op == "clz";
            while (value < 64 && ((a >> (leading ? 63 - value : value)) & 1) == 0)
                ++value;
        } else {
            const U b = arg(1);
            if ((op == "/" || op == "%") && b == 0) return trap(2);
            if (op == "+") value = a + b;
            else if (op == "-") value = a - b;
            else if (op == "*") value = a * b;
            else if (op == "/") value = a / b;
            else if (op == "%") value = a % b;
            else if (op == "&") value = a & b;
            else if (op == "|") value = a | b;
            else if (op == "^") value = a ^ b;
            else if (op == "<<") value = a << (b & 63);
            else if (op == ">>") value = a >> (b & 63);
            else if (op == "rotl") value = (a << (b & 63)) | (a >> ((U(0) - b) & 63));
            else if (op == "rotr") value = (a >> (b & 63)) | (a << ((U(0) - b) & 63));
            else if (op == "==") value = a == b;
            else if (op == "!=") value = a != b;
            else if (op == "<") value = a < b;
            else if (op == "<=") value = a <= b;
            else if (op == ">") value = a > b;
            else if (op == ">=") value = a >= b;
            else throw invalid();
        }
        reg(ins.dst) = value;
    }
    throw std::runtime_error("MXIR: empty call stack");
}
} // namespace execution

inline U interpret(const Program& p, const std::string& name,
                   const std::vector<U>& args, std::vector<std::uint8_t>& mem,
                   U& err, U budget = 10000000) {
    return execution::run(p,name,args,mem,err,budget);
}

inline U interpret_sparse(const Program& p, const std::string& name,
                          const std::vector<U>& args, SparseMemory& mem,
                          U& err, U budget = 10000000) {
    return execution::run(p,name,args,mem,err,budget);
}
} // namespace mx
