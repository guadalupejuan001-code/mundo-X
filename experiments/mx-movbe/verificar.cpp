// Referencia del simulador MX. Un bit de entrada por qubit, q0 es el menos significativo.
#include "mundo_x/mxlang.hpp"
#include "mundo_x/xasm.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using Reloj = std::chrono::steady_clock;
using U64 = std::uint64_t;
using Puertas = std::vector<std::pair<unsigned, unsigned>>;

static U64 invertir(U64 x, unsigned bits) {
  U64 r = 0;
  for (unsigned i = 0; i < bits; i += 8) r = (r << 8) | ((x >> i) & 255);
  return r;
}

// Una tanda de calentamiento y cinco medidas. Solo se cronometran las puertas.
// Repetir un número impar de veces permite verificar el resultado de cada lote.
static double medir_cx(unsigned bits, const Puertas& puertas) {
  constexpr unsigned vueltas = 1001;
  std::array<double, 5> tiempos{};
  for (unsigned lote = 0; lote <= tiempos.size(); ++lote) {
    mundo_x::CompactCore core(bits);
    const U64 entrada = 0x123456789abcdef0ULL + lote;
    for (unsigned i = 0; i < bits; ++i)
      if ((entrada >> i) & 1) core.pauli_x(i);
    const auto inicio = Reloj::now();
    for (unsigned j = 0; j < vueltas; ++j) {
      for (const auto& [a, b] : puertas) core.cnot(a, b);
      asm volatile("" : : "g"(&core) : "memory");
    }
    const auto dt = Reloj::now() - inicio;
    if (lote) tiempos[lote-1] = std::chrono::duration<double,std::nano>(dt).count() / vueltas;
    const auto esperado = invertir(entrada, bits);
    for (unsigned i = 0; i < bits; ++i)
      if (core.probability_one_z(i) != double((esperado >> i) & 1))
        throw std::runtime_error("resultado incorrecto en CompactCore");
  }
  std::sort(tiempos.begin(), tiempos.end());
  return tiempos[2];
}

static void verificar(unsigned bits) {
  const auto mx = mundo_x::compile_mx_file("movbe" + std::to_string(bits) + ".mx");
  const std::string cabecera = "backend compact\nqubits " + std::to_string(bits) + "\n";
  if (mx.xasm.compare(0, cabecera.size(), cabecera)) throw std::runtime_error("cabecera");
  const auto cuerpo = mx.xasm.substr(cabecera.size());
  std::istringstream lineas(cuerpo);
  Puertas puertas;
  std::string linea, op, extra, consultas;
  while (std::getline(lineas, linea)) {
    unsigned a, b;
    std::istringstream f(linea);
    if (!(f >> op >> a >> b) || op != "cx" || a >= bits || b >= bits || a == b || (f >> extra))
      throw std::runtime_error("se esperaba CX");
    puertas.emplace_back(a,b);
  }
  for (unsigned i = 0; i < bits; ++i) consultas += "probz " + std::to_string(i) + "\n";
  const unsigned casos = bits == 16 ? 65536 : 512;
  std::mt19937_64 rng(73);
  Reloj::duration total{};
  for (unsigned n = 0; n < casos; ++n) {
    const U64 x = bits == 16 ? n : n == 0 ? 0 : n == 1 ? ~U64(0) :
                  n < bits + 2 ? U64(1) << (n - 2) : rng();
    std::string programa = cabecera;
    for (unsigned i = 0; i < bits; ++i)
      if ((x >> i) & 1) programa += "x " + std::to_string(i) + "\n";
    std::istringstream in(programa + cuerpo + consultas);
    // Incluye análisis de XASM, inicialización, ejecución y salida de probz.
    const auto inicio = Reloj::now();
    const auto r = mundo_x::run_xasm(in);
    total += Reloj::now() - inicio;
    std::istringstream out(r.output);
    const U64 esperado = invertir(x, bits);
    for (unsigned i = 0; i < bits; ++i) {
      const std::string ref = "PROB_Z q=" + std::to_string(i)
          + (((esperado >> i) & 1) ? " p0=0 p1=1" : " p0=1 p1=0");
      if (!std::getline(out, linea) || linea != ref)
        throw std::runtime_error("error de XASM en caso " + std::to_string(n));
    }
    if (std::getline(out, linea)) throw std::runtime_error("salida adicional");
  }
  const auto cx = medir_cx(bits, puertas);
  std::cout << "SIM_MX bits=" << bits << " CX=" << puertas.size() << " casos=" << casos
            << " errores=0 run_xasm_media_ns=" << std::chrono::duration<double,std::nano>(total).count()/casos
            << " solo_cx_mediana_ns=" << cx << std::endl;
}

int main() {
  for (unsigned bits : {16,32,64}) verificar(bits);
}
