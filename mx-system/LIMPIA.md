# MX Sistemas 0.6 · Compilación desde cero

## Orden normal

En Linux ARM64, desde `mx-system`, ejecuta `make -j2` para construir el compilador. Después, cada orden comienza con un proceso nuevo y termina al publicar el objeto.

```bash
./build/mx obj examples/maquina.mx build/maquina.o
```

El lanzador `./mx` del árbol de fuentes añade la comprobación de vigencia del compilador. Invoca el mismo ejecutable `build/mx`. En x86-64 se debe añadir `--target=arm64` para compilar hacia ARM64. El objeto es ELF64 reubicable. Un programa que lo utilice necesita el enlace posterior.

El [ejecutable](src/driver.cpp) se construye como ejecutable estático independiente de posición en los servidores Linux probados. La opción de Make `MX_EXEFLAGS=` permite construirlo con bibliotecas dinámicas en entornos sin soporte de enlace estático PIE. Las órdenes que solicitan caché, sesiones, LLVM o el intérprete se delegan al [controlador extendido](driver.sh) dentro del árbol de instalación. El destino x86-64 y las opciones de LLVM siguen disponibles.

## Qué cambia durante la compilación

- El [lector](src/parser.hpp) evita copias de tokens que viven durante el análisis. El [optimizador](src/optimizer.hpp) indexa hechos por registro y conserva la comparación completa de las expresiones equivalentes dentro de cada bloque.
- El [compositor de Laplace](src/composer.hpp) identifica bucles con límites literales, paso unitario y una asignación afín. Representa cada subexpresión admisible como un par de coeficientes de `a·x + b`. Al aplicar una ley sobre otra, obtiene `(a·c, a·d + b)`. Usando duplicación, calcula los coeficientes finales módulo 2⁶⁴ sobre los bits del contador. Preserva la prueba de entrada, los casos de cero vueltas y el contador final. La versión 0.5 ya componía bucles. Esta versión evita análisis y construcción intermedia redundantes cuando puede reconocer la forma directamente.
- Ante una condición dinámica, un acceso a memoria, una llamada, un posible error o una dependencia incompatible, se conserva el análisis general. [Las pruebas](tests/composer.cpp) incluyen 864 comprobaciones específicas de la ruta literal.
- La [compilación de objetos](src/arm64/backend.hpp) valida el módulo completo, incluso al elegir una entrada. Cada trabajador optimiza y emite su función de una vez. Si otra función puede consultar el cuerpo original, lo mantiene intacto. El [emisor](src/arm64/lower.hpp) combina instrucciones en el mismo búfer y el [codificador](src/arm64/code.hpp) evita calcular expansiones de saltos cuando toda la función cabe en el alcance corto.
- La orden ordinaria de ARM64 no carga ni guarda registros de compilaciones previas. La salida se publica por sustitución atómica. Si el destino ya contiene exactamente los mismos bytes, se evita reescribirlo después de haber compilado de nuevo. En las mediciones cada destino empieza ausente.

## Protocolo de la prueba

El [banco de pruebas](tests/cold_bench.py) toma el tiempo de pared inmediatamente antes de lanzar cada orden y lo detiene después de que el proceso haya terminado. Incluye arranque, lectura del archivo, análisis, validación, Laplace, emisión, escritura, cierre y salida del proceso. Los ejecutables del compilador ya están construidos. Se excluyen la creación del texto de prueba, la comparación posterior de resultados, el enlace y la ejecución del programa resultante.

Cada ronda usa un nombre nuevo para la fuente y para cada salida. Las entradas varían entre rondas y se mantienen iguales entre versiones dentro de cada ronda. El orden de las modalidades rota. La entrada estándar se redirige a /dev/null y Clang está deshabilitado. Todas las muestras cuentan, incluida la primera. No se abre una sesión. El sistema operativo conserva su gestión normal de páginas, archivos y CPU. La prueba no fuerza un arranque del servidor ni una descarga de la caché del sistema operativo. El cierre del archivo no equivale a exigir persistencia física mediante `fsync`.

- **Máquina didáctica** compila las dos funciones de [maquina.mx](examples/maquina.mx) con una variación en el valor devuelto al agotar el presupuesto. Es el control sin bucles afines reconocidos.
- **64 leyes** compila 64 funciones con un bucle afín de aproximadamente mil millones de pasos cada una. Cambian los límites y coeficientes.
- **64 funciones mixtas** combina 40 operaciones de actualización por función con rotaciones, multiplicación y XOR, seguidas de un bucle afín. La entrada ocupa 66 583 bytes y el objeto ocupa 110 232 bytes.

Cada proceso debe producir un objeto AArch64 válido. Se comparan todos sus bytes con la salida de la [revisión 0.5](https://github.com/guadalupejuan001-code/mundo-X/commit/c3bd5b94cb008e12ddecf6168eba5fa96074a177) construida en el mismo servidor. La [preparación de integración](tests/cold_ci.sh) usa una copia temporal de esa revisión pública. Las trazas se obtienen aparte del cronómetro. Las comparaciones entre versiones incluyen los cambios de arranque, análisis y emisión. No aíslan el efecto de Laplace por sí solo.

## Resultados finales del 2 de enero de 2027

[Versión probada](https://github.com/guadalupejuan001-code/mundo-X/commit/cbec18b64b8a7d350d899be6714e8fb4ed997ba0) · [Ejecución completa](https://github.com/guadalupejuan001-code/mundo-X/actions/runs/53301077961)

Las cuatro primeras columnas de tiempos muestran **medianas en milisegundos** de 40 procesos por caso y modalidad. P95 es el valor de la posición 38 entre 40 observaciones ordenadas. La primera medida corresponde a la primera invocación cronometrada de esa modalidad dentro de cada caso.

- **Con opciones** usa en ambas revisiones `./mx obj fuente.mx salida.o --backend=mx --target=arm64 --no-cache --jobs=4`. Es la comparación directa con las mismas opciones y el mismo punto de entrada.
- **Lanzador** usa `./mx obj fuente.mx salida.o` en ARM64. Comprueba además si el compilador ya construido está al día.
- **Ejecutable** usa `./build/mx obj fuente.mx salida.o` en ARM64. El proceso arranca en cada muestra, compila, guarda el archivo y sale. La prueba en x86-64 añade `--target=arm64` tanto al lanzador como al ejecutable.

### ARM64 Neoverse-N2

[Registro de ARM64 con todas las muestras](https://github.com/guadalupejuan001-code/mundo-X/actions/runs/53301077961/job/165066827828). Ubuntu 24.04, cuatro CPU visibles y G++ 13.3.0.

| Carga | 0.5 con opciones | 0.6 con opciones | 0.6 lanzador | 0.6 ejecutable | Primera del ejecutable | P95 del ejecutable | Menos de 1 ms con el ejecutable |
|---|---:|---:|---:|---:|---:|---:|---:|
| Máquina didáctica | 4,1393 | 1,6549 | 1,6961 | 0,8442 | 0,8039 | 0,8941 | 40/40 |
| 64 leyes | 4,6976 | 2,1407 | 2,1767 | 1,3197 | 1,5825 | 1,4038 | 0/40 |
| 64 funciones mixtas | 11,3242 | 5,0114 | 5,0957 | 4,1662 | 4,1648 | 4,2996 | 0/40 |

En el proyecto mixto la relación de medianas con las mismas opciones es 2,26×. El ejecutable tardó entre 4 y 5 ms de mediana para ese proyecto. Solo la máquina pequeña quedó por debajo de 1 ms en las 40 mediciones del ejecutable. Ese caso es un control sin bucles reconocidos por Laplace. La traza de los dos módulos grandes registró 64 composiciones, cero funciones reutilizadas y cero aciertos de lectura, optimización o emisión por módulo.

Los 480 objetos de las cuatro modalidades coincidieron byte por byte en grupos de cuatro para las 120 entradas. Pasaron las 2 936 comparaciones del compositor y los 81 950 casos de ejecución nativa por variante ARM64, base y DotProd. Son comprobaciones adicionales, fuera del tiempo de compilación.

### x86-64 EPYC 9V45 con destino ARM64

[Registro de compilación cruzada](https://github.com/guadalupejuan001-code/mundo-X/actions/runs/53301077961/job/165066828119). Estas cifras corresponden al anfitrión x86-64.

| Carga | 0.5 con opciones | 0.6 con opciones | 0.6 lanzador | 0.6 ejecutable | Primera del ejecutable | P95 del ejecutable | Menos de 1 ms con el ejecutable |
|---|---:|---:|---:|---:|---:|---:|---:|
| Máquina didáctica | 3,4564 | 1,4552 | 1,4635 | 0,6208 | 0,6190 | 0,6853 | 40/40 |
| 64 leyes | 4,0165 | 1,7988 | 1,8184 | 0,9442 | 0,9603 | 0,9765 | 40/40 |
| 64 funciones mixtas | 10,4935 | 4,6369 | 4,7050 | 3,7404 | 3,8167 | 4,1831 | 0/40 |

## Repetir la prueba

En `mx-system` ejecuta las siguientes órdenes. El segundo comando es suficiente para medir la revisión actual. El tercero añade la comparación con una copia de 0.5 previamente compilada.

```bash
make -j2
python3 tests/cold_bench.py
python3 tests/cold_bench.py --baseline /ruta/0.5/mx-system --rounds 40
```

Para inspeccionar una compilación separada en ARM64, ejecuta `./build/mx obj examples/arm64.mx build/prueba.o --trace`. En la salida, `MX_COLD cache=0 session=0` confirma la ruta independiente y `laplace` cuenta las composiciones aplicadas.
