# MX Sistemas 0.3 · Lectura y emisión por funciones

[Revisión probada](https://github.com/guadalupejuan001-code/mundo-X/commit/1a860a2477e6227fa45d57b04b52d43ba1ca7c03) · [Ejecución completa](https://github.com/guadalupejuan001-code/mundo-X/actions/runs/52913884999) · [Guía](README.md) · [Ejemplo MX](examples/regiones.mx)

## Qué ocurre al cambiar una función

En el ejemplo, `energia` llena 16 bytes con el valor 3 y llama a `pasar`. Esta función llama a `actualizar`. Al principio, ninguna de las dos modifica la memoria y la suma de cuadrados vale **144**. Si se activa la escritura de un 5 sobre el primer byte, el resultado pasa a **160**. La fórmula anterior deja de ser válida aunque el texto de `energia` siga idéntico.

El grafo señala las funciones que deben revisarse. Las flechas indican llamadas.

```mermaid
flowchart TD
    E["energia · revisar el fondo"] --> P["pasar · revisar efectos"]
    P --> A["actualizar · escritura nueva"]
    I["invertir · reutilizable"]
    V["avance · reutilizable"]
```

Ambos servidores compilaron y ejecutaron los objetos de este ejemplo. La prueba verifica los 16 bytes y el código de error, además de la suma.

| Etapa de la prueba | Funciones analizadas desde el texto | Optimizadas de nuevo | Objetos compilados | Objetos reutilizados | Resultado |
|---|---:|---:|---:|---:|---:|
| Caché vacía | 5 | 5 | 5 | 0 | 144 |
| Mismo archivo | 0 | 0 | 0 | 5 | 144 |
| Se activa la escritura | 1 | 3 | 3 | 2 | 160 |
| Solo se pide `avance` | 0 | 0 | 0 | 1 | Solo exporta `mx_avance` |

La tercera fila muestra por qué hace falta revisar a los llamadores. MX puede insertar el cuerpo pequeño de `actualizar` dentro de `pasar`. La operación cambia también lo que `energia` puede deducir de la memoria.

### Repetir el ejemplo sin modificar el original

Desde `mx-system`, con las [herramientas de la guía](README.md), estas órdenes dejan los archivos de prueba en un nuevo directorio dentro de `build`.

```bash
make -j2
d=$(mktemp -d build/regiones-XXXXXX)
cp examples/regiones.mx "$d/prueba.mx"
./mx obj "$d/prueba.mx" "$d/prueba.o" --jobs=4 --cache="$d/cache" --trace
./mx obj "$d/prueba.mx" "$d/prueba.o" --jobs=4 --cache="$d/cache" --trace
./mx run "$d/prueba.mx" energia 5 --cache="$d/cache"
sed -i 's/# store8/store8/' "$d/prueba.mx"
./mx obj "$d/prueba.mx" "$d/prueba.o" --jobs=4 --cache="$d/cache" --trace
./mx run "$d/prueba.mx" energia 5 --cache="$d/cache"
./mx obj "$d/prueba.mx" "$d/avance.o" --entry=avance --cache="$d/cache" --trace
nm -g --defined-only "$d/avance.o"
```

Las llamadas a `run` usan el intérprete. [La prueba nativa](tests/check.sh) enlaza y ejecuta los objetos con un pequeño programa C++.

## Cómo funciona

1. **Localizar las regiones.** En cada invocación se lee el archivo completo para identificar su estado. Si su contenido coincide con un índice guardado, se reutilizan los límites. Cuando cambia, el [lector](src/reader.hpp) examina bloques de 8 KiB en paralelo. Al unir sus resultados resuelve comentarios y saltos de línea que cruzan cortes, y empareja las llaves.
2. **Analizar las funciones.** Cada región de texto exacta puede recuperar su MXIR y sus llamadas. El [analizador](src/parser.hpp) procesa los fragmentos pendientes con estado privado. Las posiciones se guardan relativas a la función para preservar los diagnósticos si cambia de línea. Editar un comentario dentro de un cuerpo puede obligar a analizar ese cuerpo de nuevo.
3. **Validar y elegir.** Se comprueban firmas, duplicados, llamadas, ciclos, profundidad y límites sobre el módulo entero en cada compilación. Ante un error, se consulta también el analizador secuencial para mantener la prioridad diagnóstica. `--entry` selecciona una función y todas las que alcanza, incluso las indirectas. `run` aplica esta selección automáticamente.
4. **Propagar cambios.** El [compilador](src/pipeline.hpp) combina el identificador de cada función con los de sus dependencias transitivas. El optimizador global vuelve a considerar a los llamadores afectados. Cada trabajador consulta las mismas funciones originales, sin modificarlas. Laplace y el análisis de estados de [0.2](LAPLACE.md) se ejecutan en las regiones pendientes.
5. **Emitir los fragmentos.** Cada función recibe un [emisor LLVM](src/llvm.hpp) con sus propios registros y su propio búfer. El identificador de emisión depende del MXIR efectivo, sin números de línea, y de la opción DotProd. Una nueva optimización puede volver a producir el mismo fragmento y reutilizarlo. En modo de módulo completo se ensamblan los fragmentos en orden de origen.
6. **Construir el objeto.** En modo `--split`, el [controlador nativo](native.py) crea unidades LLVM independientes que declaran sus llamadas externas. Ejecuta Clang en paralelo para los objetos pendientes y usa un enlace parcial en orden estable. Solo publica el resultado final de una compilación correcta. Un único objeto no necesita enlace parcial.

Las operaciones de cada función mantienen el orden necesario para memoria, control y errores. El análisis global, la unión de regiones y el enlace final conservan fases ordenadas. El trabajo de una primera lectura sigue creciendo con el tamaño del texto. La unidad principal de paralelismo y reutilización es la función. Un archivo con una única función grande deja menos oportunidades que uno con muchas funciones independientes.

### Leer la traza

| Campo | Interpretación |
|---|---|
| `functions`, `selected`, `edges` | Funciones totales, funciones seleccionadas y relaciones de llamada distintas en la selección |
| `chunks`, `index_hits` | Bloques inspeccionados para reconstruir el índice y acierto del índice completo |
| `read_workers`, `opt_workers`, `emit_workers` | Trabajadores asignados por etapa, incluidas las consultas de caché |
| `parsed`, `read_hits` | Funciones analizadas desde texto y recuperadas |
| `optimized`, `opt_hits` | Funciones optimizadas y recuperadas |
| `emitted`, `emit_hits` | Cuerpos LLVM nuevos y recuperados |
| `compiled`, `reused` | Objetos nativos generados y recuperados en modo separado |

`compiled=0` aún puede incluir lectura, validación, recuperación, escritura de fragmentos y enlace. Las cifras cuentan funciones, no tiempo de CPU.

### Persistencia y límites

La [caché de MXIR](src/cache.hpp) está separada por revisión del compilador. Las [estructuras guardadas](src/records.hpp) usan campos acotados y cada registro se comprueba contra su clave y contenido. La caché nativa distingue el LLVM de entrada, el ejecutable y la versión de Clang, las opciones y el destino. Para `--native` incorpora datos de la CPU. Se publican los registros con cambios de nombre atómicos. Si una entrada llega truncada o con una huella incorrecta, el compilador la reconstruye.

Usa un directorio local de confianza. Los registros pueden contener código, nombres y objetos nativos. Las comprobaciones de integridad sirven para detectar daños accidentales. La caché no tiene desalojo automático. `make clean` elimina todo `build`, incluida la caché predeterminada y cualquier otro resultado guardado ahí. Los directorios personalizados permanecen. `--no-cache` permite ejecutar sin leer ni escribir resultados previos.

## Mediciones reproducibles

[ARM64 Neoverse-N2](https://github.com/guadalupejuan001-code/mundo-X/actions/runs/52913884999/job/163817563041) y [x86-64 Intel Xeon Platinum 8573C](https://github.com/guadalupejuan001-code/mundo-X/actions/runs/52913884999/job/163817562780). Ambos servidores mostraron cuatro CPU lógicas, Ubuntu 24.04, G++ 13.3.0 y Clang 18.1.3. Cada cifra representa una mediana en milisegundos por compilación. Las dos pruebas usan programas de distinto tamaño.

### Lectura, optimización y producción de LLVM

[Prueba de 64 funciones](tests/pipeline_bench.py), 63 511 bytes de código MX y siete rondas. Cada muestra inicia un proceso de `build/mxc` y envía la salida a `/dev/null`. Se alterna el orden de los controles sin caché y se contrasta, fuera del cronómetro, el LLVM de la edición con la salida completa de un trabajador.

| Servidor | 1 trabajador sin caché | 4 sin caché | 4 con caché vacía | Sin cambios | Editar 1 de 64 |
|---|---:|---:|---:|---:|---:|
| ARM64 | 30,602 | 13,315 | 20,643 | 10,394 | 10,763 |
| x86-64 | 35,649 | 18,696 | 26,656 | 12,387 | 12,974 |

Con la caché desactivada, la relación de las medianas al pasar de uno a cuatro trabajadores fue **2,30× en ARM64** y **1,91× en x86-64**. Es la ruta de MX hasta producir LLVM, antes de invocar Clang.

### Objeto ELF completo

[Prueba de 24 funciones independientes](tests/native_cache.py), cinco rondas. Incluye el controlador, Clang, la caché cuando corresponde y el enlace parcial. El control `--whole --no-cache --jobs=1` compila el programa entero. Las demás columnas usan `--split --jobs=4` con un directorio nuevo por ronda. La repetición tiene que generar el mismo objeto y la edición debe compilar una única función y recuperar las otras 23.

| Servidor | Módulo completo | Separado con caché vacía | Sin cambios | Editar 1 de 24 |
|---|---:|---:|---:|---:|
| ARM64 | 135,431 | 241,836 | 95,616 | 111,530 |
| x86-64 | 146,274 | 340,842 | 104,101 | 126,309 |

La primera compilación separada fue más cara. Lanza un proceso de Clang por función y guarda las entradas iniciales. Para una edición independiente, el tiempo mediano bajó **17,6 % en ARM64** y **13,6 % en x86-64** respecto a reconstruir todo el módulo. La ruta completa puede ser preferible para una compilación única o para que LLVM optimice entre funciones. Los resultados miden compilación en estos servidores. El tiempo de ejecución de la máquina virtual en Android requiere una prueba distinta.

### Comprobaciones

```bash
make -j2 test
make bench
```

- [Lector](tests/reader.cpp). 201 entradas válidas y 30 rechazos, con comentarios, cortes de bloque, ubicaciones y límites.
- [Compilación incremental](tests/pipeline.py). Cambios transitivos, firmas inválidas, ciclos, reordenamiento, recuperación tras daños y ocho compilaciones concurrentes.
- [Objetos](tests/native_cache.py). 12 288 casos de ejecución, salidas idénticas con distinto número de trabajadores, recuperación de tres entradas dañadas o intercambiadas y conservación del último objeto válido tras un error.
- [Regresiones de Laplace](tests/frontier.cpp). 30 001 comparaciones nativas de valor, memoria y errores. También pasaron las pruebas de memoria por tramos, aritmética, circuitos y SDOT en ARM64.

Los registros de la ejecución conservan las muestras de cada ronda bajo `MX_IR_SAMPLE` y `MX_NATIVE_SAMPLE`. Los resúmenes son `MX_IR_BENCH` y `MX_NATIVE_BENCH`.
