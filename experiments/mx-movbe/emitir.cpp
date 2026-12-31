// Traductor experimental aislado MX -> XASM -> permutación -> AArch64.
// Solo acepta redes de CX que implementen exactamente un cambio de endianness.
#include "mundo_x/mxlang.hpp"
#include <cstdint>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

static std::string emitir(const std::string& ruta, unsigned bits) {
    auto p = mundo_x::compile_mx_file(ruta);
    std::istringstream xasm(p.xasm);
    std::string linea;
    if (!std::getline(xasm, linea) || linea != "backend compact" ||
        !std::getline(xasm, linea) || linea != "qubits " + std::to_string(bits))
        throw std::runtime_error("cabecera MX inesperada");
    // La fila i expresa el bit i como XOR de bits de entrada. CX es lineal
    // sobre estos bits y no introduce fases. No se enumeran 2^64 estados.
    std::vector<std::uint64_t> filas(bits);
    for (unsigned i=0; i<bits; ++i) filas[i] = std::uint64_t{1} << i;
    unsigned puertas = 0;
    while (std::getline(xasm, linea)) {
        std::istringstream in(linea);
        std::string op, extra;
        unsigned origen, destino;
        if (!(in >> op >> origen >> destino) || op != "cx" || (in >> extra) ||
            origen >= bits || destino >= bits || origen == destino)
            throw std::runtime_error("solo se admite CX");
        filas[destino] ^= filas[origen];
        ++puertas;
    }
    for (unsigned i=0; i<bits; ++i) {
        const unsigned j = (bits/8 - 1 - i/8)*8 + i%8;
        if (filas[i] != (std::uint64_t{1} << j))
            throw std::runtime_error("la red no invierte exactamente los bytes");
    }
    std::cerr << "PROOF width=" << bits << " cx=" << puertas
              << " linear_rows_ok=" << bits << '\n';
    // Registro 0 como plantilla. La VM asigna los registros reales al emitir.
    if (bits == 16) return "rev16 w0, w0";
    if (bits == 32) return "rev w0, w0";
    if (bits == 64) return "rev x0, x0";
    throw std::runtime_error("ancho");
}

int main() try {
    std::string salida = ".text\n";
    for (unsigned bits : {16U,32U,64U})
        salida += emitir("movbe"+std::to_string(bits)+".mx", bits) + "\n";
    std::cout << salida;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
