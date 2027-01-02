#pragma once

#include "ir.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mx {
namespace frontend {

struct Token {
    std::string text;
    unsigned line, column;
};

[[noreturn]] inline void error(const Token& t, const std::string& message) {
    throw std::runtime_error(std::to_string(t.line) + ":" + std::to_string(t.column) + " " + message);
}

inline bool digit(char c) { return c >= '0' && c <= '9'; }
inline bool letter(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

inline std::vector<Token> tokenize(std::string_view src, unsigned line=1, unsigned col=1,
                                   std::size_t* header_end=nullptr) {
    if (src.size() > 1024 * 1024) error({"", 1, 1}, "fuente de más de 1 MiB");
    std::vector<Token> out;
    // The module header needs three tokens plus EOF. Bound the initial
    // allocation even when the source consists mostly of comments.
    out.reserve(header_end ? 4 : std::min<std::size_t>(src.size()/2+1,4096));
    std::size_t i = 0;
    while (i < src.size() && (!header_end || out.size()<3)) {
        const char c = src[i];
        if (c == '\n' || c == '\r') {
            ++i;
            if (c == '\r' && i < src.size() && src[i] == '\n') ++i;
            ++line;
            col = 1;
            continue;
        }
        if (c == ' ' || c == '\t') { ++i; ++col; continue; }
        if (c == '#' || (c == '/' && i+1 < src.size() && src[i+1] == '/')) {
            while (i < src.size() && src[i] != '\n' && src[i] != '\r') { ++i; ++col; }
            continue;
        }
        if (out.size() >= 131072) error({"", line, col}, "demasiados tokens");
        const auto start = i;
        if (letter(c) || digit(c)) {
            while (i < src.size() && (digit(src[i]) || letter(src[i]))) ++i;
            if (i - start > 128) error({"", line, col}, "nombre o número demasiado largo");
        } else {
            const char next = i+1 < src.size() ? src[i+1] : 0;
            if ((c=='&' || c=='|') && next==c)
                error({"", line, col}, "operador no disponible '" + std::string(2,c) + "'");
            if ((c=='-' && next=='>') ||
                (next=='=' && (c=='=' || c=='!' || c=='<' || c=='>')) ||
                ((c=='<' || c=='>') && next==c)) i += 2;
            else if (std::string_view("(){}:;,=+-*/%<>!~&|^").find(c) != std::string::npos) ++i;
            else error({"", line, col}, "carácter no válido");
        }
        out.push_back({std::string(src.substr(start, i - start)), line, col});
        col += static_cast<unsigned>(i - start);
    }
    if(header_end) *header_end=i;
    out.push_back({"", line, col});
    return out;
}

inline std::uint64_t number(const Token& t) {
    const auto& s = t.text;
    unsigned base = 10;
    std::size_t i = 0;
    if (s.size() >= 2 && s[0] == '0') {
        if (s[1] == 'x' || s[1] == 'X') { base = 16; i = 2; }
        if (s[1] == 'b' || s[1] == 'B') { base = 2; i = 2; }
    }
    if (i == s.size()) error(t, "faltan dígitos en el número");
    std::uint64_t n = 0;
    for (; i < s.size(); ++i) {
        const char c = s[i];
        unsigned d = 16;
        if (digit(c)) d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        if (d >= base) error(t, "número no válido '" + s + "'");
        if (n > (std::numeric_limits<std::uint64_t>::max() - d) / base)
            error(t, "número fuera del intervalo de u64");
        n = n * base + d;
    }
    return n;
}

// Signo negativo para operaciones sin valor de retorno.
inline const std::map<std::string, int> builtins{
    {"size", 0}, {"bswap16", 1}, {"bswap32", 1}, {"bswap64", 1},
    {"popcount", 1}, {"clz", 1}, {"ctz", 1}, {"rotl", 2}, {"rotr", 2},
    {"load8", 1}, {"load16", 1}, {"load32", 1}, {"load64", 1},
    {"store8", -2}, {"store16", -2}, {"store32", -2}, {"store64", -2},
    {"find8", 3}, {"fill8", -3}, {"copy", -3}, {"dot_i8", 3}
};

inline bool keyword(std::string_view name) {
    return name == "backend" || name == "system" || name == "fn" || name == "u64" ||
           name == "let" || name == "var" || name == "reg" || name == "while" ||
           name == "if" || name == "else" || name == "return";
}

inline int precedence(std::string_view op) {
    if (op.size()==1) switch (op[0]) {
        case '|': return 1;
        case '^': return 2;
        case '&': return 3;
        case '<': case '>': return 5;
        case '+': case '-': return 7;
        case '*': case '/': case '%': return 8;
        default: return 0;
    }
    if (op == "==" || op == "!=") return 4;
    if (op == "<=" || op == ">=") return 5;
    if (op == "<<" || op == ">>") return 6;
    return 0;
}

// Descenso recursivo. Las llamadas se comprueban al terminar el módulo para
// que la declaración de una función pueda aparecer después de su primer uso.
struct Call { Token name; int arity; };
struct Unit { Function fn; std::vector<Call> calls; std::size_t tokens; };

class Parser {
    struct Local { int reg; bool writable; };
    const std::vector<Token> tokens;
    std::size_t pos = 0;
    Program program;
    std::map<std::string, std::size_t> index;
    std::vector<std::vector<Call>> calls;
    std::vector<std::map<std::string, Local>> scopes;
    U next_label = 0;
    std::size_t instructions = 0;

    Function& fn() { return program.funcs.back(); }
    const Token& here() const { return tokens[pos]; }
    bool accept(std::string_view s) {
        if (here().text != s) return false;
        ++pos;
        return true;
    }
    void expect(std::string_view s) {
        if (!accept(s)) error(here(), "se esperaba '" + std::string(s) + "'");
    }
    const Token& identifier(bool declaration) {
        const Token& t = here();
        if (t.text.empty() || !letter(t.text[0]) || keyword(t.text))
            error(t, "se esperaba un identificador");
        if (declaration && builtins.count(t.text)) error(t, "nombre reservado '" + t.text + "'");
        ++pos;
        return t;
    }
    void check_depth(int depth) const {
        if (depth > 128) error(here(), "anidamiento superior a 128 niveles");
    }
    const Local* lookup(const Token& t) const {
        for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope) {
            const auto it = scope->find(t.text);
            if (it != scope->end()) return &it->second;
        }
        return nullptr;
    }
    int new_reg(const Token& t) {
        if (fn().regs >= 1024) error(t, "más de 1024 registros en una función");
        return fn().regs++;
    }
    int declare(const Token& name, bool writable) {
        const int r = new_reg(name);
        if (!scopes.back().emplace(name.text, Local{r, writable}).second)
            error(name, "declaración duplicada de '" + name.text + "'");
        return r;
    }
    int emit(const Token& at, std::string op, int dst, std::vector<int> args = {},
             U imm = 0, std::string callee = {}) {
        if (fn().code.size() >= 4096) error(at, "más de 4096 instrucciones MXIR en una función");
        if (instructions >= 32768) error(at, "más de 32768 instrucciones MXIR en un módulo");
        ++instructions;
        fn().code.push_back({std::move(op), dst, std::move(args), imm, std::move(callee),
                             static_cast<int>(at.line)});
        return dst;
    }
    int call(const Token& name, int depth, bool as_statement) {
        if (lookup(name)) error(name, "la variable '" + name.text + "' no es una función");
        expect("(");
        std::vector<int> args;
        if (!accept(")")) {
            do {
                if (args.size() == 16) error(here(), "más de 16 argumentos");
                args.push_back(expression(depth + 1));
            } while (accept(","));
            expect(")");
        }
        const int count = static_cast<int>(args.size());
        const auto b = builtins.find(name.text);
        if (b != builtins.end()) {
            const int arity = b->second;
            if (count != (arity < 0 ? -arity : arity))
                error(name, "número incorrecto de argumentos en '" + name.text + "'");
            if (arity < 0 && !as_statement)
                error(name, "'" + name.text + "' no produce un valor");
            return emit(name, name.text, arity < 0 ? -1 : new_reg(name), std::move(args));
        }
        calls.back().push_back({name, count});
        return emit(name, "call", new_reg(name), std::move(args), 0, name.text);
    }
    int operand(int depth) {
        const Token& t = here();
        if (accept("(")) {
            const int value = expression(depth + 1);
            expect(")");
            return value;
        }
        if (accept("-") || accept("~") || accept("!")) {
            const int x = expression(depth + 1, 9);
            return emit(t, t.text == "-" ? "neg" : t.text, new_reg(t), {x});
        }
        if (!t.text.empty() && digit(t.text[0])) {
            ++pos;
            return emit(t, "const", new_reg(t), {}, number(t));
        }
        const Token& name = identifier(false);
        if (here().text == "(") return call(name, depth, false);
        const auto* local = lookup(name);
        if (!local) error(name, "variable desconocida '" + name.text + "'");
        return local->reg;
    }
    int expression(int depth, int min_prec = 1) {
        check_depth(depth);
        int left = operand(depth);
        for (;;) {
            const int prec = precedence(here().text);
            if (prec < min_prec) return left;
            const Token& op = tokens[pos++];
            const int right = expression(depth + 1, prec + 1);
            left = emit(op, op.text, new_reg(op), {left, right});
        }
    }

    // true si el control no puede salir del bloque sin devolver un valor.
    bool block(int depth, bool nested = true) {
        check_depth(depth);
        expect("{");
        if (nested) scopes.emplace_back();
        bool returns = false;
        while (!accept("}")) {
            if (here().text.empty()) error(here(), "falta '}'");
            if (returns) error(here(), "instrucción inalcanzable tras un retorno");
            returns = statement(depth);
        }
        if (nested) scopes.pop_back();
        return returns;
    }
    bool statement(int depth) {
        check_depth(depth);
        const Token& t = here();
        if (accept("return")) {
            const int value = expression(1);
            expect(";");
            emit(t, "ret", -1, {value});
            return true;
        }
        if (accept("let") || accept("var") || accept("reg")) {
            const Token& name = identifier(true);
            if (accept(":")) expect("u64");
            expect("=");
            const int value = expression(1);
            expect(";");
            const int dst = declare(name, t.text != "let");
            emit(name, "mov", dst, {value});
            return false;
        }
        if (accept("while")) {
            const U head = next_label++, end = next_label++;
            // La condición puede observar memoria. Evaluarla tras la etiqueta
            // incluso si aparentemente solo depende de un parámetro.
            emit(t, "label", -1, {}, head);
            const int cond = expression(1);
            emit(t, "jz", -1, {cond}, end);
            if (!block(depth + 1)) emit(t, "jmp", -1, {}, head);
            emit(t, "label", -1, {}, end);
            return false;
        }
        if (accept("if")) {
            const U other = next_label++;
            const int cond = expression(1);
            emit(t, "jz", -1, {cond}, other);
            const bool yes = block(depth + 1);
            if (!accept("else")) {
                emit(t, "label", -1, {}, other);
                return false;
            }
            const U end = yes ? 0 : next_label++;
            if (!yes) emit(t, "jmp", -1, {}, end);
            emit(t, "label", -1, {}, other);
            const bool no = here().text == "if" ? statement(depth + 1) : block(depth + 1);
            if (!yes) emit(t, "label", -1, {}, end);
            return yes && no;
        }
        const Token& name = identifier(false);
        if (here().text == "(") {
            call(name, 0, true);
        } else {
            const auto* local = lookup(name);
            if (!local) error(name, "variable desconocida '" + name.text + "'");
            if (!local->writable) error(name, "no se puede modificar '" + name.text + "'");
            expect("=");
            const int value = expression(1);
            emit(name, "mov", local->reg, {value});
        }
        expect(";");
        return false;
    }
    void function(std::size_t reserve=0) {
        if (program.funcs.size() >= 128) error(here(), "más de 128 funciones");
        expect("fn");
        const Token& name = identifier(true);
        if (!index.emplace(name.text, program.funcs.size()).second)
            error(name, "función duplicada '" + name.text + "'");
        program.funcs.emplace_back();
        fn().code.reserve(reserve);
        fn().name = name.text;
        calls.emplace_back();
        scopes.emplace_back();
        next_label = 0;
        expect("(");
        if (!accept(")")) {
            do {
                if (fn().params == 16) error(here(), "más de 16 parámetros");
                const Token& param = identifier(true);
                expect(":");
                expect("u64");
                declare(param, false);
                ++fn().params;
            } while (accept(","));
            expect(")");
        }
        expect("->");
        expect("u64");
        if (!block(1, false)) error(name, "falta return en una ruta de '" + name.text + "'");
        scopes.pop_back();
    }
    int call_depth(std::size_t i, std::vector<int>& states) const {
        if (states[i] > 0) return states[i];
        states[i] = -1;
        int depth = 1;
        for (const auto& c : calls[i]) {
            const auto found = index.find(c.name.text);
            if (found == index.end()) error(c.name, "función desconocida '" + c.name.text + "'");
            const auto j = found->second;
            if (c.arity != program.funcs[j].params)
                error(c.name, "número incorrecto de argumentos en '" + c.name.text + "'");
            if (states[j] == -1) error(c.name, "llamada recursiva a '" + c.name.text + "'");
            const int d = 1 + call_depth(j, states);
            if (d > 32) error(c.name, "cadena de más de 32 llamadas");
            if (d > depth) depth = d;
        }
        return states[i] = depth;
    }

public:
    explicit Parser(std::string_view src, unsigned line=1, unsigned column=1)
        : tokens(tokenize(src,line,column)) {}

    // Parse a complete, independent function. Errors retain file coordinates.
    // Successful units keep relative positions, so they can move between edits.
    Unit parse_unit() {
        const auto line=here().line, column=here().column;
        function(std::min<std::size_t>(tokens.size()/2,4096));
        if(!here().text.empty()) error(here(), "se esperaba el fin de la función");
        for(auto& t:fn().code) t.line-=int(line-1);
        for(auto& c:calls.front()){
            if(c.name.line==line) c.name.column-=column-1;
            c.name.line-=line-1;
        }
        return {std::move(fn()),std::move(calls.front()),tokens.size()-1};
    }
    Program parse() {
        expect("backend");
        expect("system");
        expect(";");
        if (here().text.empty()) error(here(), "se esperaba al menos una función");
        while (!here().text.empty()) function();
        std::vector<int> states(program.funcs.size(), 0);
        for (std::size_t i = 0; i < states.size(); ++i) call_depth(i, states);
        return std::move(program);
    }
};

} // namespace frontend

inline Program parse(const std::string& source) {
    return frontend::Parser(source).parse();
}
} // namespace mx
