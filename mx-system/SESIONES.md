# MX Sistemas 0.5 · Latencia de compilación

La unidad de trabajo de una edición es la función y sus dependencias. Una sesión mantiene abierto el compilador y conserva una sola versión correcta del módulo. La siguiente orden sigue leyendo la fuente para detectar modificaciones aunque el tamaño y la fecha no hayan cambiado.

## Uso con un editor o una terminal

En Linux, dentro de `mx-system`, ejecuta estas órdenes.

```bash
make -j2
./mx session examples/arm64.mx build/programa.o --jobs=4
```

Escribe `build` en una línea para compilar. Guarda los cambios en el archivo, pide otro `build` y repite. `quit` o el fin de la entrada cierra el proceso. Una tubería permite comprobar la reutilización sin editar nada.

```bash
printf 'build\nbuild\nquit\n' | ./mx session examples/arm64.mx build/programa.o
```

La primera respuesta incluye `kind=cold` y la segunda `kind=exact parsed=0 optimized=0 emitted=0`. Cada petición recibe una línea por la salida estándar. Tras un error se recibe `ERROR`, el diagnóstico va a la salida de error y la sesión permanece abierta.

| Campo | Interpretación |
|---|---|
| `kind` | `cold` para la primera versión válida, `exact` para texto idéntico y `edit` para texto modificado |
| `parsed` | Funciones analizadas otra vez desde el texto |
| `optimized` | Funciones que pasaron por el optimizador en esta petición |
| `emitted` | Funciones convertidas de nuevo en instrucciones ARM64 |
| `selected` | Funciones incluidas en el objeto final |
| `bytes` | Tamaño del objeto ELF |
| `written` | Vale 1 si se publicó el archivo y 0 si el existente ya contenía los mismos bytes |

Cada sesión usa el emisor ARM64 propio con destino ELF64 Linux. Las opciones se fijan al arrancar. Se admiten `--jobs=N`, `--entry=nombre`, `--trace`, `--dotprod` y uno de `--raw` o `--local`. La sesión usa memoria del proceso, sin caché de disco. Para cambiar de archivo o de opciones, abre otra sesión. Si se modifica el propio compilador, reinicia la sesión para usar la nueva versión.

## Trabajo que se elimina

1. **Composición de Laplace.** En el [compositor](src/composer.hpp), una transición escalar conocida de la forma `x ← ax + b` se representa con dos coeficientes. Componerla sobre `x ← cx + d` da `(ac, ad+b)`. Las potencias se calculan por duplicación con aritmética de 64 bits. Se evita construir matrices de capacidad para dieciséis variables en ese caso. La versión anterior ya componía las repeticiones. Se agiliza el propio cálculo durante la compilación.
2. **Efectos de memoria.** El [análisis de llamadas](src/state_graph.hpp) propaga las escrituras desde cada función hacia sus llamadores por las aristas inversas. En la ruta por etapas el resumen se construye bajo demanda al primer fallo de caché de optimización.
3. **Edición.** La [sesión](src/session.hpp) compara los cuerpos completos, admite reordenamientos y valida firmas, llamadas y ciclos del módulo entero. El [grafo](src/pipeline.hpp) marca los cambios transitivos que afectan a la optimización global. Los símbolos sin cambios se reutilizan y el [ELF](src/arm64/elf.hpp) se ensambla según el orden actual.
4. **Texto idéntico.** La sesión reutiliza el ELF de la última versión válida. Antes de omitir la escritura [compara los bytes](src/compiler_io.hpp) de la salida. Si el archivo falta o se ha alterado, lo repone. Un fallo de análisis o escritura conserva la última versión válida.
5. **Procesos independientes.** En `mx obj --backend=mx` y la salida completa de `mx llvm`, se guarda el resultado asociado a la fuente exacta, el tipo de salida, la selección, el modo de optimización, DotProd y la versión de compilador. `--trace` conserva la inspección y reparación por etapas. LLVM con fragmentos sigue generando los archivos que necesita el controlador. La selección predeterminada de `mx obj` continúa siendo LLVM.

## Medición

El [banco](tests/session_bench.py) compila desde texto MX hasta un objeto ARM64, con cuatro trabajadores y Clang desactivado. Incluye 64 funciones independientes y 64 bucles afines de mil millones de vueltas cada uno. El archivo tiene 66 583 bytes y el objeto de referencia 110 232. Se cambia un literal de una función. Se comprueba cada objeto contra una compilación limpia sin caché, fuera del cronómetro.

Cada ronda empieza con salida nueva y caché vacía en cada modalidad. La primera petición incluye arrancar el proceso, compilar y escribir. Después se repite sin editar y finalmente se cambia un literal. El tiempo incluye lectura, solicitud y respuesta de la sesión y, cuando corresponde, publicación de la salida. El banco rota el orden de las modalidades y descarta una ronda de calentamiento. Los compiladores C++ se construyen antes. Las cifras son medianas de tiempo de pared en milisegundos.

### Servidores de integración, 15 rondas

[Revisión probada](https://github.com/guadalupejuan001-code/mundo-X/commit/22767c174a5f8e01b902dc4ca6d362c5bf5e241a) · [Muestras ARM64](https://github.com/guadalupejuan001-code/mundo-X/actions/runs/53289420747/job/165030221589) · [Muestras x86-64](https://github.com/guadalupejuan001-code/mundo-X/actions/runs/53289420747/job/165030221839)

| Anfitrión y modo de MX 0.5 | Primera compilación | Sin cambios | Editar una función |
|---|---:|---:|---:|
| ARM64 Neoverse-V3, orden independiente | 13,586 ms | 4,107 ms | 8,174 ms |
| ARM64 Neoverse-V3, sesión | 6,665 ms | 0,093 ms | 0,543 ms |
| x86-64 EPYC 9V74, orden independiente | 21,107 ms | 6,159 ms | 10,999 ms |
| x86-64 EPYC 9V74, sesión | 11,350 ms | 0,169 ms | 0,786 ms |

Ambos servidores ejecutaron Ubuntu 24.04 con cuatro CPU visibles y G++ 13.3. La sesión en ARM64 tardó entre 0,518 y 0,638 ms en las 15 ediciones. La razón de medianas frente a abrir MX 0.5 en cada edición fue de 15,06. En la repetición idéntica fue de 44,01. La sesión evita nuevos arranques, transferencias de caché y trabajo de compilación. El banco no aísla la contribución de cada optimización matemática.

### Comparación local de versiones, 21 rondas

La opción `--baseline` ejecuta el controlador de la [revisión 0.4](https://github.com/guadalupejuan001-code/mundo-X/commit/c7eafa7128b5ec797fd86d362fccb4f246f4bd6f) en el mismo anfitrión local x86-64 que la versión 0.5. Las tres modalidades generaron los mismos objetos antes y después de la edición.

| Versión local | Primera compilación | Sin cambios | Editar una función |
|---|---:|---:|---:|
| 0.4, orden independiente | 42,549 ms | 33,370 ms | 32,172 ms |
| 0.5, orden independiente | 28,716 ms | 10,601 ms | 18,011 ms |
| 0.5, sesión | 16,974 ms | 0,207 ms | 0,895 ms |

En la sesión local 14 de las 21 ediciones quedaron por debajo de 1 ms. Los resultados dependen del tamaño de las funciones, sus dependencias y la carga del equipo. Mover todo el trabajo a una única función grande o cambiar una dependencia compartida por muchas funciones aumenta el coste. Incluso en una repetición idéntica, leer la fuente y comprobar el objeto depende de sus tamaños. Estas pruebas miden compilación y excluyen el enlace, la ejecución del programa y la VM de producción.

### Reproducir y verificar

```bash
make -j2
python3 tests/session.py
python3 tests/results.py
python3 tests/session_bench.py
# Si se ha compilado también la revisión 0.4 en otra carpeta
python3 tests/session_bench.py --baseline /ruta/0.4/mx-system --rounds 21
```

Las pruebas de [sesión](tests/session.py) cubren reordenamientos, cambios transitivos, entradas parciales, errores y recuperación. Las pruebas de [salida completa](tests/results.py) comprueban que los modos y destinos permanezcan separados y que un registro dañado se regenere. Los [casos del compositor](tests/composer.cpp) comparan la ley escalar contra la matriz original en 2 138 combinaciones y ejecutan 2 072 comparaciones diferenciales. El servidor ARM64 superó también los 81 950 casos por variante del banco nativo anterior, en modo base y con DotProd.
