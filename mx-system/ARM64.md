# MX Sistemas 0.4 para ARM64

Con `--backend=mx`, MX convierte el MXIR optimizado en instrucciones AArch64 y escribe un objeto ELF64 para Linux. Este camino funciona aunque Clang no esté instalado. El compilador sigue implementado en C++17. El enlazador del anfitrión une el objeto con el programa que lo llama.

## Reproducción

Desde la raíz de esta rama en Linux con las dependencias del [README](README.md), ejecuta lo siguiente.

```bash
cd mx-system
make -j2
MX_CLANG=/bin/false ./mx obj examples/arm64.mx build/directo.o --backend=mx --target=arm64 --jobs=4 --no-cache --trace
./mx obj examples/arm64.mx build/llvm.o --backend=llvm --whole --target=arm64
readelf -h -r -s build/directo.o
make -j2 test
bash tests/direct.sh bench
```

En un servidor ARM64, `objdump -dr build/directo.o` muestra el código y las referencias de llamada. El banco detecta `asimddp` en Linux antes de ejecutar la segunda variante. Para generar esa variante manualmente, añade `--dotprod` a ambas órdenes de compilación. El objeto resultante requiere que la CPU admita esas instrucciones. En x86-64 se puede comprobar el compilador cruzado. El banco omite los tiempos de ARM64 en esa arquitectura.

## Qué resuelve el emisor

| Componente | Trabajo |
|---|---|
| [Coordinación](src/arm64/backend.hpp) | Compila en paralelo las funciones seleccionadas por el lector de 0.3. Guarda instrucciones y referencias simbólicas por función. Separa la caché de la variante base y la de SDOT. |
| [Selección](src/arm64/lower.hpp) | Emite control de flujo, aritmética, comparaciones y llamadas. Fusiona multiplicación y suma, combina comparaciones con saltos y usa operandos inmediatos de un solo uso. |
| [Registros](src/arm64/frame.hpp) | Asigna registros por intervalos de vida, los amplía en bucles y usa la pila si se agotan. Observa la convención AAPCS64 y alinea la pila a 16 bytes. |
| [Memoria y vectores](src/arm64/ops.hpp) | Comprueba los intervalos antes de sus efectos. Implementa relleno, copia con solapamiento, búsqueda y producto punto INT8 con signo. Emplea NEON y opcionalmente SDOT. |
| [Patrones](src/arm64/patterns.hpp) | Reconoce funciones equivalentes al acceso con inversión de bytes de MOVBE y expresiones afines. El resto pasa por el generador general. |
| [Codificación](src/arm64/code.hpp) | Escribe palabras de 32 bits, resuelve etiquetas y expande ramas condicionales que exceden el alcance inmediato. |
| [Objeto](src/arm64/elf.hpp) | Empaqueta las funciones en orden estable, conserva los símbolos y escribe reubicaciones `R_AARCH64_CALL26`. |

El contrato de cada función empieza con la memoria, su tamaño y un puntero al error inicializado a cero. Después admite hasta 16 argumentos de MX. Los cinco primeros entran en X3 a X7 y los demás viajan por la pila. Un error de intervalo escribe 1 y una división por cero escribe 2. La función devuelve cero al fallar y conserva las escrituras anteriores al error.

## Cómo se midió

El [controlador](tests/direct.sh) compila [los núcleos](examples/arm64.mx) y [la máquina](examples/maquina.mx) por ambas rutas. Las dos reciben las optimizaciones de MXIR, incluida la composición de Laplace. El camino de MX lleva `MX_CLANG=/bin/false`. LLVM recibe el módulo completo con `-O3 -fPIC`. Se renombran los símbolos de referencia y se enlazan ambos objetos en el mismo ejecutable sin LTO. En modo DotProd se comprueba la presencia de SDOT en los dos objetos.

El [banco](tests/direct.cpp) comprueba el retorno, el error, el contenido de la memoria y dos bytes de guarda contra una referencia independiente. La semilla es 403201. Cada medición tiene dos rondas de calentamiento y 20 pares cronometrados con orden alterno, una copia idéntica de los datos y verificación posterior del acumulado y la memoria. Los registros `MX04_SAMPLES` contienen los 20 pares. Las tablas muestran la mediana de nanosegundos por llamada, con el coste del bucle y de la llamada indirecta. No incluyen la compilación ni el enlace.

- `mini_vm` escribe diez bytes y ejecuta cinco instrucciones de la máquina didáctica. Incluye preparar el programa y llamar a `ejecutar`.
- `vm_loop` invoca directamente `ejecutar` con 64 entradas preparadas fuera del cronómetro. El programa carga un valor de 128 a 191, lo decrementa módulo 256 y salta hasta llegar a cero. Guarda el resultado, lo lee y se detiene. Son de 260 a 386 instrucciones por llamada, con media exacta de 323. Cada ronda recorre las 64 entradas 32 veces.
- `fixed_1G` y `affine_1M` miden transiciones compuestas. El primer caso tiene coeficientes y número de pasos conocidos en compilación. En el segundo se pasan como parámetros. Ninguno ejecuta literalmente todas las vueltas originales.
- `find_miss_4096` busca un byte ausente. `copy_4096` copia entre dos regiones separadas. Las pruebas de corrección cubren también solapamientos. `dot_8195` incluye un resto de tres elementos.
- Los datos del banco de tiempos se reutilizan en un búfer de 32 KiB. Las cifras representan trabajo repetido con memoria caliente. El servidor de integración puede variar entre ejecuciones.

## Resultados del servidor

[Revisión 526e2adc](https://github.com/guadalupejuan001-code/mundo-X/commit/526e2adc1b7065e255f34a5ef932fcee8d22a4c1) · [Ejecución completa](https://github.com/guadalupejuan001-code/mundo-X/actions/runs/52926474379) · [Registro ARM64 con muestras y desensamblado](https://github.com/guadalupejuan001-code/mundo-X/actions/runs/52926474379/job/163858687616)

GitHub Actions, Ubuntu 24.04 ARM64, Neoverse-N2, cuatro CPU visibles, Clang 18.1.3 y G++ 13.3.0. Pasaron las dos plataformas de integración. El servidor ARM64 ejecutó **81 950 casos por variante**, con las mismas entradas para ambas variantes. El conjunto incluye 60 000 accesos con inversión de bytes, 281 casos de la demostración y 512 del bucle precargado. Los 34 885 fallos de intervalo y las 377 divisiones por cero esperadas coincidieron con la referencia. También pasaron las [pruebas de regresión](tests/a64_regression.sh) y las comprobaciones [de caché y aislamiento](tests/a64_cli.py).

**El resultado más cercano a una VM en marcha es el bucle precargado.** En modo base MX tardó 575,61 ns por programa frente a 480,37 ns de LLVM, un 19,8 % más. Dividir por 323 da 1,78 y 1,49 ns por instrucción didáctica como promedio de este programa. La demostración corta tardó 10,03 y 5,07 ns respectivamente. No se pueden trasladar esas cifras a instrucciones x86, al arranque de un sistema ni a un teléfono.

El desensamblado de `mx_ejecutar` muestra que LLVM divide los códigos de operación en dos grupos y usa `CSEL` para elegir el siguiente contador de programa. MX conserva la cadena de comparaciones y un salto condicional. En `mx_demo`, LLVM integra el intérprete en la función de preparación y MX conserva una llamada. Estas diferencias señalan dónde investigar. La medición conjunta no permite atribuir un porcentaje a cada una.

En la prueba de 8192 pares INT8 con signo, MX base necesitó 370,92 ns y LLVM 646,83 ns. Con SDOT ambos rondaron los 186 ns. La búsqueda sin coincidencia favoreció a MX en los 20 pares, y la copia de 4096 bytes favoreció a LLVM en los 20 pares. Una razón LLVM / MX superior a 1 indica menos tiempo para MX. Las diferencias pequeñas deben interpretarse teniendo en cuenta la variación entre rondas.

### ARM64 base

| Operación | Llamadas por ronda | MX ns | LLVM ns | LLVM / MX | Pares con MX más rápido |
|---|---:|---:|---:|---:|---:|
| `load16` | 1000000 | 1.7687 | 1.7683 | 0.9998 | 7/20 |
| `load32` | 1000000 | 1.7687 | 1.7684 | 0.9998 | 10/20 |
| `load64` | 1000000 | 1.7683 | 1.7683 | 1.0000 | 13/20 |
| `store16` | 1000000 | 1.7683 | 1.7684 | 1.0001 | 11/20 |
| `store32` | 1000000 | 1.7682 | 1.7683 | 1.0000 | 11/20 |
| `store64` | 1000000 | 1.7683 | 1.7687 | 1.0003 | 11/20 |
| `mul_add` | 1000000 | 1.7682 | 1.7683 | 1.0001 | 15/20 |
| `fixed_1G` | 1000000 | 1.7684 | 1.7683 | 1.0000 | 10/20 |
| `affine_1M` | 100000 | 13.2678 | 14.4451 | 1.0887 | 20/20 |
| `fill_delta_4096` | 4096 | 39.2866 | 40.0698 | 1.0199 | 20/20 |
| `dot_8192` | 2048 | 370.9175 | 646.8340 | 1.7439 | 20/20 |
| `dot_8195` | 2048 | 371.7947 | 722.3914 | 1.9430 | 20/20 |
| `find_miss_4096` | 4096 | 92.3364 | 116.1858 | 1.2583 | 20/20 |
| `copy_4096` | 4096 | 79.7998 | 55.1748 | 0.6914 | 0/20 |
| `call` | 500000 | 5.9791 | 5.5195 | 0.9231 | 0/20 |
| `mini_vm` | 200000 | 10.0312 | 5.0650 | 0.5049 | 0/20 |
| `vm_loop` | 2048 | 575.6067 | 480.3652 | 0.8345 | 0/20 |

### ARM64 con DotProd

| Operación | Llamadas por ronda | MX ns | LLVM ns | LLVM / MX | Pares con MX más rápido |
|---|---:|---:|---:|---:|---:|
| `load16` | 1000000 | 1.7684 | 1.7685 | 1.0000 | 11/20 |
| `load32` | 1000000 | 1.7684 | 1.7685 | 1.0000 | 10/20 |
| `load64` | 1000000 | 1.7683 | 1.7685 | 1.0001 | 13/20 |
| `store16` | 1000000 | 1.7683 | 1.7684 | 1.0001 | 10/20 |
| `store32` | 1000000 | 1.7683 | 1.7683 | 1.0000 | 10/20 |
| `store64` | 1000000 | 1.7682 | 1.7683 | 1.0000 | 13/20 |
| `mul_add` | 1000000 | 1.7682 | 1.7682 | 1.0000 | 11/20 |
| `fixed_1G` | 1000000 | 1.7682 | 2.0624 | 1.1664 | 20/20 |
| `affine_1M` | 100000 | 13.5704 | 14.4470 | 1.0646 | 20/20 |
| `fill_delta_4096` | 4096 | 39.3191 | 40.1560 | 1.0213 | 20/20 |
| `dot_8192` | 2048 | 186.2100 | 186.5029 | 1.0016 | 11/20 |
| `dot_8195` | 2048 | 186.8252 | 187.4854 | 1.0035 | 12/20 |
| `find_miss_4096` | 4096 | 92.5444 | 116.2148 | 1.2558 | 20/20 |
| `copy_4096` | 4096 | 80.3782 | 55.1328 | 0.6859 | 0/20 |
| `call` | 500000 | 5.9664 | 5.5162 | 0.9245 | 0/20 |
| `mini_vm` | 200000 | 10.0188 | 5.1394 | 0.5130 | 0/20 |
| `vm_loop` | 2048 | 575.8355 | 480.1250 | 0.8338 | 0/20 |

### Accesos con inversión de bytes

El banco recorre el código del objeto hasta el retorno de éxito y cuenta también las comprobaciones de límites. En los seis casos el tiempo observado ronda los 1,77 ns por llamada en ambos emisores. La ruta de éxito de MX es más corta. Por ejemplo, para leer 32 bits emite `SUBS`, `CCMP`, `B.LO`, `LDR`, `REV` y `RET`.

| Dirección | Bits | Instrucciones MX | Instrucciones LLVM |
|---|---:|---:|---:|
| Lectura | 16 | 6 | 8 |
| Lectura | 32 | 6 | 7 |
| Lectura | 64 | 6 | 7 |
| Escritura | 16 | 7 | 9 |
| Escritura | 32 | 7 | 8 |
| Escritura | 64 | 7 | 8 |

Las funciones modelan el acceso a memoria de MOVBE. Para 16 bits devuelven el valor extendido con ceros. El código de una VM x86 todavía tendría que preservar los bits altos del registro invitado al escribir en su parte baja. Este banco no incluye la decodificación de x86, la traducción de direcciones ni los dispositivos de la máquina.

### Evolución de la prueba

La [primera ejecución](https://github.com/guadalupejuan001-code/mundo-X/actions/runs/52925572968/job/163855753228) midió 166,64 ns en la búsqueda base sin coincidencia. La [segunda](https://github.com/guadalupejuan001-code/mundo-X/actions/runs/52926040493/job/163857270421) midió 92,37 ns al buscar por bloques de 64 bytes y 15,08 ns en la demostración de la máquina. La revisión final redujo de 83 a 55 las instrucciones estáticas de `mx_ejecutar` y añadió la prueba precargada. Las comparaciones principales de las tablas usan exclusivamente la última ejecución, con ambos emisores en el mismo proceso.
