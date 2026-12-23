# Mundo X con proyección de Laplace

Prototipo C++17 local para Linux x86-64. Se usó GCC 14.2 -O3 en AMD EPYC 9V74. Ejecutar en esta carpeta para generar copias de las pruebas.

```
for p in bench query scale; do
  g++ -std=c++17 -I. -O3 "$p.cpp" -o "$p" && ./"$p" > "$p.repeat.csv" || exit 1
done
python3 summary.py
```

summary.py resume los CSV originales por medianas en el orden de columnas, omitiendo n, seed, mixed y NA del cálculo. bench genera results.csv, query genera queries.csv y scale genera scale.csv. Cada fila es una semilla y una medición. Hubo procesos concurrentes y variación de carga. Para comparar rendimiento en otro equipo conviene repetir en reposo. Las cifras de microsegundos son orientativas.

## Procedencia y alcance

El paquete REVERSE-Windows-132.15-Laplace-Deduccion, base Carriles.1, incluye deps/mundo-X. De allí proceden las tres cabeceras de native/include/mundo_x sin cambios y las primeras 59 líneas de pc-android/native/x86_laplace_boolean.hpp en projection.hpp, con un tipo mínimo para las operaciones lógicas. La integración nueva en laplace.hpp usa Term::compose y Term::value. No carga la CPU x86 ni el resto del gobernador. La clase mxlab::Engine acepta ancho y Circuit. Si fallback está activo se consulta el objeto ReducedExactTRepresentation original. Límite de retorno de 65536 componentes. No hay poda. El modo compacto admite hasta 63 qubits.

Tras H en cada qubit desde cero, CZ añade 4ab, T añade a y CNOT-T(objetivo)-CNOT añade a XOR b al exponente módulo 8 de exp(iπ/4). Se guarda una lista de términos. Cada amplitud cuesta O(n + términos). La representación crece con la longitud del circuito. No se hace una simplificación general de circuitos. En el caso mixed se añade otra ronda H,T en cada qubit y se delega al motor original. Cero términos indica esa delegación.

## Entrelazamiento

En los grafos de 2m qubits, la matriz binaria de CZ entre mitades es triangular superior con diagonal unidad. Las filas de la matriz de amplitudes son caracteres distintos de m bits, ortogonales al sumar sobre la otra mitad. Las fases internas de cada mitad multiplican filas o columnas por fases unitarias. La matriz reducida es I/2^m y la entropía es m bits en ese corte. Las H y T adicionales son locales y conservan esa entropía. No se afirma maximalidad en todos los cortes.

## Medición

results.csv mide la construcción a partir del mismo circuito ya generado, sin destrucción ni validación. Pico incremental de bytes solicitados vivos mediante operator new escalar, sin pila, metadatos del asignador, circuito de entrada ni referencia. No equivale al RSS. La referencia DenseCore64 aplica cada puerta y se compara mediante solapamiento normalizado al cuadrado y control de norma a 1e-8. F_old se omite por encima de 12 por el coste de dense_from_reduced. F_new incluye todas las amplitudes hasta 16. Los redondeos pueden dar valores ligeramente superiores a uno.

queries.csv mide por separado X en el primer qubit multiplicado por Z en sus vecinos CZ. El motor anterior usa pauli_expectation y el nuevo suma pares de amplitudes sin guardar el vector. Esta consulta aún recorre 2^n amplitudes. Se exige diferencia menor de 1e-9. scale.csv contrasta 1024 índices aleatorios por circuito mediante recorrido directo de cada puerta sobre los bits tras la capa H, acumulando fases complejas. Esa prueba no certifica la fidelidad global. No se extrapolan tiempos del motor anterior por encima de 16.
