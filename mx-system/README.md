# MX Sistemas 0.6

Esta rama incorpora `backend system;` al proyecto Mundo X. Permite escribir funciones con memoria, registros locales, llamadas y control de flujo dinámico. La herramienta genera objetos ELF para Linux x86-64 y ARM64 que pueden enlazarse con C o C++. El compilador de circuitos existente sigue disponible sin cambios.

[Compilación limpia y tiempos de 0.6](LIMPIA.md) · [Sesiones, Laplace y latencia de 0.5](SESIONES.md) · [Emisor ARM64 y mediciones de 0.4](ARM64.md) · [Arquitectura y resultados de 0.3](REGIONES.md) · [Ejemplo de cinco funciones](examples/regiones.mx) · [Pruebas y mediciones 0.2](LAPLACE.md) · [Ejemplos de Laplace](examples/laplace.mx) · [Resultados históricos 0.1](RESULTADOS.md) · [Máquina de ejemplo](examples/maquina.mx) · [Memoria por reglas](examples/estados.mx) · [Operaciones de la VM](examples/vm.mx)

## Compilación normal en ARM64

Desde la raíz del repositorio en Linux ARM64, prepara el compilador una vez y compila un programa.

```bash
cd mx-system
make -j2
./build/mx obj examples/maquina.mx build/maquina.o
```

Cada invocación de `mx obj` para ARM64 usa por defecto el emisor de MX y Laplace, sin caché de compilación ni sesión. Lee el archivo, construye el objeto y termina. En x86-64 añade `--target=arm64` para obtener ese mismo objeto. La orden `./mx obj` del árbol de fuentes también comprueba si hace falta reconstruir el compilador. [Medición del proceso completo y límites](LIMPIA.md).

## Primera prueba

En Linux se usan Bash, GNU Make, Coreutils, G++ con C++17, hilos y los archivos de desarrollo de OpenSSL para las huellas de la caché. El emisor directo de ARM64 está integrado en el compilador. Para las pruebas completas y la comparación con LLVM hacen falta además Python 3, GNU binutils y Clang. El flujo probado usa Ubuntu 24.04 con `build-essential libssl-dev python3 binutils clang`. Ejecuta estas órdenes desde la raíz de la rama.

```bash
cd mx-system
make -j2
./mx run examples/maquina.mx demo 41
./mx run examples/vm.mx invertir16 0x1234
./mx run examples/estados.mx ejemplo --mem=72
```

La primera orden de ejecución entrega **42**. La máquina pequeña carga 41, suma uno, guarda el byte, lo lee y se detiene. Sus seis códigos de operación sirven para comprobar el lenguaje, sin depender de una ISO. El segundo programa devuelve 13330, que equivale a 0x3412. El tercero calcula 68 719 476 733 bytes con valor cero en un espacio lógico de 64 GiB con tres excepciones.

## Sesión opcional para editores

Desde `mx-system`, abre una sesión para un archivo y un objeto ARM64.

```bash
./mx session examples/arm64.mx build/ejemplo.o
```

Escribe `build` y pulsa Intro. Después de guardar cambios al archivo, vuelve a escribir `build`. Termina con `quit`. La sesión conserva la última versión válida en memoria. También se puede controlar por una tubería desde un editor. [Protocolo, límites y mediciones de 0.5](SESIONES.md).

La opción explícita `--cache=DIR` habilita reutilización en disco para objetos ARM64 de MX. `--trace` permite comprobar las etapas. `--no-cache` deshabilita la caché también en las rutas que la usan por defecto.

## Emisor ARM64 de 0.4

En Linux x86-64 o ARM64 puedes generar un objeto AArch64 con el [emisor propio](src/arm64/backend.hpp). Este ejemplo desactiva Clang, omite la caché y muestra las funciones emitidas.

```bash
MX_CLANG=/bin/false ./mx obj examples/arm64.mx build/arm64.o --backend=mx --target=arm64 --no-cache --trace
readelf -h -r build/arm64.o
```

Añade `--dotprod` si la CPU que lo ejecutará admite SDOT. El emisor directo trabaja por función y genera el ELF en memoria. Las opciones `--whole`, `--split`, `--native` y la orden `asm` son exclusivas de LLVM. Los objetos x86-64 continúan usando LLVM. También puedes pedir `--backend=llvm` explícitamente para ARM64. [Arquitectura, límites, prueba de la máquina y comparación nativa](ARM64.md).

## Regiones y caché de 0.3

El [lector](src/reader.hpp) identifica regiones en paralelo y analiza funciones independientes. El [compilador](src/pipeline.hpp) registra qué funciones se llaman y vuelve a validar todo el módulo, incluso si encuentra resultados previos. El [emisor LLVM](src/llvm.hpp) genera cada función en un búfer independiente. El [controlador nativo](native.py) compila los fragmentos pendientes y enlaza los objetos en orden estable.

```bash
./mx obj examples/regiones.mx build/regiones.o --backend=llvm --jobs=4 --trace
./mx obj examples/regiones.mx build/regiones.o --backend=llvm --jobs=4 --trace
./mx obj examples/regiones.mx build/avance.o --backend=llvm --entry=avance --trace
./mx run examples/regiones.mx energia 5
```

Si solo cambias el número de trabajadores, se pueden reutilizar las mismas entradas. La segunda compilación debe mostrar `compiled=0 reused=5`. La tercera genera un objeto que exporta solo `mx_avance`. El cálculo de energía devuelve 144. [Prueba con una edición que cambia el resultado a 160](REGIONES.md).

| Opción | Uso |
|---|---|
| `--jobs=N` | De 1 a 32 trabajadores por etapa. De forma predeterminada se usan hasta cuatro. |
| `--trace` | Registra en la salida de error los trabajos y las reutilizaciones. |
| `--entry=nombre` | Selecciona una función y sus dependencias para `ir`, `plan`, `header`, `llvm`, `asm` u `obj`. La orden `run` lo hace automáticamente. |
| `--cache=DIR` | Selecciona un directorio de confianza para almacenar entradas de compilación. El controlador de LLVM usa `build/cache` por defecto. |
| `--no-cache` | Omite la lectura y escritura de resultados persistentes. |
| `--split` | Genera objetos por función y los reúne con un enlace parcial. Es el modo predeterminado de `obj` con LLVM para el anfitrión. |
| `--whole` | Envía un módulo completo a Clang. Es el modo predeterminado de `obj` con LLVM y destino explícito. La salida `asm` usa siempre un solo módulo. |

La emisión separada puede costar más en la primera compilación e impedir algunas optimizaciones entre funciones de LLVM. Para medir ambos modos en el proyecto concreto, usa `--whole` y `--split`. En compilación cruzada con varios objetos, `--split` requiere un enlazador compatible, como `ld.lld`.

## Ver qué trabajo elimina MX

```bash
./mx plan examples/laplace.mx
./mx run examples/laplace.mx ejemplo --mem=4096
./mx run examples/laplace.mx energia_delta 0 68719476736 3 30000 5 --sparse --mem=68719476736
./mx run examples/laplace.mx fijo 7 --budget=32
```

El primer programa devuelve **36 880**. Después de llenar 4 096 bytes con 3 y cambiar uno a 5, la suma de cuadrados es `4096 × 9 − 9 + 25`. La segunda prueba aplica la misma idea a 64 GiB lógicos. El intérprete devuelve **618 475 290 640** y comunica tres tramos. La última aplica mil millones de veces la transición `x = 3*x + 7` desde 7. Produce **4 525 363 033 753 621 511** con aritmética de 64 bits.

Con `./mx ir examples/laplace.mx --local` se puede observar el producto punto que queda tras una modificación. Con `./mx ir examples/laplace.mx` aparecen las correcciones por byte. La orden `plan` resume las funciones transformadas. Los contadores de aristas, visitas y uniones se refieren a las funciones analizadas para búsquedas o productos punto. El campo `laplace` cuenta los bucles compuestos. Son estadísticas del análisis estático.

## Escribir una función

```mx
backend system;

fn suma(p: u64, n: u64) -> u64 {
    reg acumulador = 0;
    var i = 0;
    while i < n {
        let valor = load8(p + i);
        acumulador = acumulador + valor;
        i = i + 1;
    }
    return acumulador;
}
```

El llamador entrega la memoria y el tamaño. Las posiciones se cuentan en bytes desde cero. `reg` y `var` son dos formas de declarar un registro virtual mutable. El destino decide qué registros físicos utilizar. Los parámetros y `let` son inmutables. Se admiten llamadas a funciones definidas más adelante, bloques, `if`, `else if`, `else`, `while` y `return`. Cada camino debe devolver un valor. Las llamadas recursivas se rechazan.

| Área | Comportamiento |
|---|---|
| Enteros | `u64` sin signo, módulo 2 elevado a 64. Literales decimales, hexadecimales o binarios. |
| Operadores | `+ - * / %`, `& \| ^ ~`, `<< >>`, `== != < <= > >=`, negación aritmética y `!`. Las comparaciones devuelven 0 o 1. Cero es falso. |
| Bits | `popcount`, `clz`, `ctz`, `rotl`, `rotr`, `bswap16/32/64`. Desplazamientos y rotaciones usan los seis bits bajos del contador. Para cero, `clz` y `ctz` dan 64. |
| Memoria | `size()`, `load8/16/32/64(p)` y `store8/16/32/64(p,x)`. Little-endian, incluso en posiciones sin alinear. |
| Operaciones de bloques | `fill8(p,n,x)`, `copy(destino,origen,n)` admite solapamiento. `find8(p,n,x)` devuelve el índice relativo de la primera coincidencia o n si no existe. |
| Producto punto | `dot_i8(a,b,n)` interpreta cada byte como INT8 con signo y devuelve la suma módulo 2 elevado a 64. La ruta ARM64 con `--dotprod` requiere un procesador con esa extensión. |

Los argumentos se evalúan de izquierda a derecha. Una operación que falla interrumpe la ejecución antes de sus escrituras. Los cambios de instrucciones anteriores permanecen. Las operaciones de bloques comprueban el intervalo completo. Un intervalo vacío puede comenzar al final de la memoria.

## Generar código nativo

```bash
./mx check examples/vm.mx
./mx ir examples/vm.mx --raw
./mx ir examples/vm.mx
./mx llvm examples/vm.mx > build/vm.ll
./mx header examples/vm.mx > build/vm.h
./mx obj examples/vm.mx build/vm.o
./mx obj examples/vm.mx build/vm-arm64.o --target=arm64 --dotprod
./mx asm examples/vm.mx build/vm-arm64.s --target=arm64 --dotprod
./mx asm examples/vm.mx build/vm-x86.s --target=x86_64
./mx xasm ../examples/mx_bell.mx
```

`--native` habilita las capacidades de la máquina de compilación solo para el destino local. La opción `--raw` omite el optimizador de MXIR. Con `--local` se conserva el optimizador de MX Sistemas 0.1. Por defecto se habilitan las transformaciones de 0.2. La ruta LLVM usa Clang con optimización O3. El controlador permite elegir el ejecutable de Clang mediante `MX_CLANG`.

La función exportada recibe un puntero válido a la región de bytes, el tamaño, un puntero separado a un entero de error inicializado en cero y, a continuación, los argumentos MX. Los nombres exportados comienzan por `mx_`. Por ejemplo, desde C se puede llamar al objeto local con este programa.

```c
#include <stdio.h>
#include "vm.h"
int main(void) {
    uint8_t datos[] = {0x12, 0x34, 0x56, 0x78};
    uint64_t error = 0;
    uint64_t valor = mx_leer32(datos, sizeof datos, &error, 0);
    if (error) return 1;
    printf("%llx\n", (unsigned long long)valor);
    return 0;
}
```

Guardado como `build/uso.c`, se enlaza con `cc build/uso.c build/vm.o -o build/uso`. La salida esperada es `12345678`. El proceso anfitrión debe aportar un búfer válido de la longitud indicada. La ruta LLVM puede necesitar las rutinas de memoria de la biblioteca C. El emisor directo implementa las operaciones de memoria dentro del objeto.

## Qué optimiza MX

1. [El analizador](src/parser.hpp) comprueba sintaxis, ámbitos y retornos por función. El lector comprueba también firmas y dependencias del conjunto. Construye [MXIR](src/ir.hpp) con registros virtuales, etiquetas y efectos explícitos.
2. [El compositor](src/composer.hpp) reconoce bucles afines de una variable con contador de paso unitario. Evalúa la ley con Laplace cuando conoce los coeficientes y las vueltas. Puede generar una fórmula directa o composición binaria para entradas dinámicas.
3. [El optimizador](src/optimizer.hpp) expande llamadas cortas con efectos conocidos, propaga constantes, reutiliza cálculos puros, detecta permutaciones de bits y elimina resultados sin uso. Conserva lecturas y divisiones que podrían fallar.
4. [El análisis de flujo](src/state_graph.hpp) sigue una región uniforme comprobada a través de bifurcaciones y bucles. Puede sustituir `dot_i8(p,p,n)` por la suma de fondo y ajustes por escritura. Para `find8` examina las posiciones que pudieron cambiar y el primer hueco. Si una ruta pierde la garantía sobre el intervalo, MX mantiene la consulta original. [Detalles y límites](LAPLACE.md).
5. [El intérprete](src/interpreter.hpp) permite contrastar los estados. [El emisor](src/llvm.hpp) genera LLVM IR. Clang y LLVM deciden las instrucciones finales, asignan registros físicos y generan objetos.
6. El [emisor ARM64 de MX](src/arm64/lower.hpp) recibe el mismo MXIR optimizado. Selecciona instrucciones, asigna registros, resuelve saltos y construye el [ELF](src/arm64/elf.hpp) directamente.

## Límites de esta versión

- La memoria por reglas de [estados.mx](examples/estados.mx) usa un encabezado de 24 bytes y una tabla ordenada de 16 bytes por excepción. El ejemplo con 72 bytes admite tres excepciones y rechaza una cuarta. Esa cifra excluye pila, código y memoria del proceso. La búsqueda usa búsqueda binaria y la inserción puede desplazar la tabla. Reiniciar descarta lógicamente las entradas y no borra de forma segura el búfer antiguo.
- En la consola, `--mem=N` establece los bytes lógicos y `--budget=N` limita el trabajo. La memoria densa admite hasta 64 MiB. El modo opcional `--sparse` mantiene hasta 65 536 [tramos](src/sparse.hpp) y admite tamaños de hasta 2⁶⁴−1 bytes lógicos. Los errores son 1 por intervalo, 2 por división o resto por cero, 3 por presupuesto del intérprete y 4 por exceso de tramos. El coste en pasos depende de las optimizaciones. El código nativo no aplica ese presupuesto.
- Hasta 16 parámetros, 32 niveles de llamadas, 128 funciones y 1 024 registros virtuales por función en la entrada. Las transformaciones globales pueden usar hasta 2 048 registros y 8 192 instrucciones por función. Las entradas de sistema no combinan circuitos cuánticos y código de sistemas dentro del mismo archivo.
- El compilador está escrito en C++17. Esta rama no sustituye la implementación de la VM de producción. Genera objetos para funciones y sigue necesitando al anfitrión para servicios del sistema.

## Validación

```bash
make -j2 test
make bench
```

El [flujo de integración](../.github/workflows/mx-sistemas.yml) ejecuta los casos de referencia y las comparaciones nativas en ambas arquitecturas. Las pruebas conservan sus semillas y publican las muestras de tiempo de cada ronda.
