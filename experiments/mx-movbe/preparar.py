"""Instrumenta exclusivamente una copia desechable del banco de prueba."""
from pathlib import Path
import struct
import sys

root = Path(sys.argv[1]).resolve()
binary = Path(sys.argv[2]).read_bytes()
ops = struct.unpack('<3I', binary)
if ops != (0x5ac00400, 0x5ac00800, 0xdac00c00):
    raise ValueError(f"ensamblado distinto: {ops}")
print('Plantillas de MX ensambladas:', *(hex(x) for x in ops))

def replace_once(s, before, after):
    if s.count(before) != 1:
        raise ValueError(f"revisión incompatible: {before[:65]!r}")
    return s.replace(before, after)

# Una sola compilación del banco. Se elige la ruta al crear el bloque,
# no dentro del bucle de instrucciones del invitado.
emit = root / 'x86_mundo_x_strings_arm64.inc'
s = emit.read_text()
original = 'if (w == 2) a.w(0x5AC00400U | (R << 5) | R); else a.rev(w == 8, R, R);'
code = '''
    static const bool via_mx = std::getenv("MODO_MX") != nullptr;
    // Marca una vez por dirección y ancho. Se excluye la vuelta fría.
    static bool vistos[2][9] = {};
    if (!vistos[storing][w]) {
        vistos[storing][w] = true;
        std::fprintf(stderr, "EMIT mode=%s width=%u store=%d\\n",
                     via_mx ? "mx" : "base", w*8, int(storing));
    }
    if (!via_mx) { ORIGINAL }
    else {
        const unsigned plantilla = w == 2 ? OP16 : (w == 4 ? OP32 : OP64);
        a.w(plantilla | (R << 5) | R);
    }
'''.replace('ORIGINAL', original)
for n, op in zip((16, 32, 64), ops):
    code = code.replace('OP'+str(n), hex(op)+'U')
emit.write_text(replace_once(s, original, code))
cpu = root / 'x86_cpu.hpp'
cpu.write_text('#include <cstdio>\n#include <cstdlib>\n'+cpu.read_text())

# Misma dirección, datos, código de control y cuenta de vueltas para A/B.
# Añadimos los otros cuatro casos sin cambiar las formas de 32/64 originales.
test = root / 'tests' / 'x86_ether_fuzz_test.cpp'
s = test.read_text()
i = s.index('struct Form { const char* name; unsigned form, w, prefix, count; };', s.index('if (std::getenv("PRUEBA_CADENAS")'))
i = s.index('for (const auto& f : {', i)
j = s.index('std::vector<std::uint8_t> code{0xba', i)
s = s[:i] + '''for (const auto& f : {
              Form{"load32", 0, 4, 0, 0}, Form{"store64", 1, 8, 0, 0},
              Form{"load16", 0, 2, 0, 0}, Form{"store16", 1, 2, 0, 0},
              Form{"load64", 0, 8, 0, 0}, Form{"store32", 1, 4, 0, 0}}) {
          ''' + s[j:]
s = replace_once(s,
    '''else if (!f.form) code.insert(code.end(), {0x0f, 0x38, 0xf0, 0x43, 0x10});
          else code.insert(code.end(), {0x48, 0x0f, 0x38, 0xf1, 0x43, 0x10});''',
    '''else {
            if (f.w == 2) code.push_back(0x66);
            if (f.w == 8) code.push_back(0x48);
            code.insert(code.end(), {0x0f, 0x38, std::uint8_t(0xf0 | f.form), 0x43, 0x10});
          }''')
# No usar el mínimo. Dejar fuera una vuelta de calentamiento y reportar las 5.
i = s.index('std::uint64_t best =', i)
j = s.index('return 0;', i)
s = s[:i] + '''if (!expected.halted) return 1;
          for (unsigned round = 0; round < 6; ++round) {
            const auto got = nucleus.run(code, initial, cap);
            if (const auto d = difference(expected, got); !d.empty()) {
              std::cerr << "DIFF " << f.name << " " << d << std::endl;
              return 1;
            }
            if (round) std::cout << "TIME " << f.name << " " << double(got.elapsed_ns) / double(turns) << std::endl;
          }
        }
        ''' + s[j:]
test.write_text(s)
