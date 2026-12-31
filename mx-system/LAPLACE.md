# MX Sistemas 0.2 · Estados, excepciones y composición con Laplace

[Revisión probada](https://github.com/guadalupejuan001-code/mundo-X/commit/4940afa3126387f2d1cad5d0f172c0d653816720) · [Pruebas en ambos servidores](https://github.com/guadalupejuan001-code/mundo-X/actions/runs/52912117778) · [Programa MX](examples/laplace.mx) · [Guía](README.md)

## La prueba de los 4 096 bytes

```mx
backend system;
fn ejemplo() -> u64 {
    fill8(0,4096,3);
    store8(2048,5);
    return dot_i8(0,0,4096);
}
```

Al salir de la función, quien la llamó debe encontrar un 5 en la posición 2 048 y un 3 en cada una de las demás. La suma de cuadrados empieza en **4 096 × 9 = 36 864**. Al cambiar un byte, MX resta 9 y suma 25. El resultado es **36 880**. El objeto nativo conserva el llenado y la escritura. La optimización evita leer otra vez los 4 096 bytes.

La escritura puede tener posición y valor desconocidos al compilar. La función `energia_delta` demuestra ese caso. Si el destino está fuera de la región y dentro de la memoria que entregó el llamador, se escribe sin cambiar la suma. Si está fuera de la memoria, la operación falla y se mantienen las escrituras previas. Cuando dos modificaciones coinciden, la segunda descuenta el valor actualizado.

## Mediciones nativas

Medianas en nanosegundos por llamada, con el búfer ya reservado. La columna local usa `--local`, que conserva las optimizaciones de MX Sistemas 0.1. La columna global activa las transformaciones de 0.2. El factor divide la mediana local por la global. En las seis comparaciones la versión global tardó menos en las 13 rondas.

| Servidor | Trabajo en cada llamada | Local (ns) | Global (ns) | Factor |
|---|---|---:|---:|---:|
| [ARM64 Neoverse-N2](https://github.com/guadalupejuan001-code/mundo-X/actions/runs/52912117778/job/163811815953) | Llenar, modificar y sumar cuadrados de 4 096 bytes | 86,599 | 40,782 | 2,12× |
| ARM64 | Misma operación con 65 536 bytes | 1 354,537 | 607,023 | 2,23× |
| [x86-64 AMD EPYC 7763](https://github.com/guadalupejuan001-code/mundo-X/actions/runs/52912117778/job/163811816226) | Llenar, modificar y sumar cuadrados de 4 096 bytes | 209,822 | 80,669 | 2,60× |
| x86-64 | Misma operación con 65 536 bytes | 2 701,932 | 748,951 | 3,61× |
| ARM64 | Resultado final de 1 000 000 de pasos afines | 590 242,000 | 14,582 | 40 478× |
| x86-64 | Resultado final de 1 000 000 de pasos afines | 1 243 824,750 | 23,773 | 52 321× |

Los dos últimos casos miden una **recurrencia matemática pura**. El algoritmo original ejecuta un millón de actualizaciones dependientes. La versión compuesta procesa los 20 bits del contador. Esta diferencia de algoritmos explica la escala del factor. El resultado mide el tiempo de obtener el estado final. No representa la velocidad de un millón de instrucciones x86 arbitrarias ni permite calcular una relación de instrucciones ARM por instrucción x86.

### Método y controles

- [Compilación del control](tests/frontier.sh) y [medición](tests/frontier.cpp). Dos objetos separados con el mismo programa y la misma opción de CPU, Clang 18.1.3 con `-O3`, sin LTO. GNU binutils renombra los símbolos del objeto local. El programa de prueba se compila con G++ 13.3.0. ARM64 utilizó `--dotprod` en ambos objetos y x86-64 utilizó `--native`.
- Se alternó el orden en 13 rondas después de cuatro comprobaciones de igualdad. Se reutilizó la memoria. Por ronda se hicieron 8 192 llamadas para 4 KiB y 512 para 64 KiB, con índice y valor variables. En la recurrencia se midieron cuatro llamadas locales y 100 000 globales por ronda para obtener lotes de varios milisegundos. Se varía la semilla y se consume la suma de las salidas. La compilación queda fuera del cronómetro.
- El registro guarda las parejas por ronda bajo `STATE_SAMPLES` y las medianas bajo `STATE_BENCH`. Es una ejecución de servidores compartidos. Los decimales describen promedios por lote. El teléfono y la VM completa requieren sus propias pruebas.
- El [control independiente frente a C](tests/speed.cpp) usa 16 rondas y otros casos. En ARM64, con 8 192 productos INT8 sobre datos variados, C con SDOT explícito tardó 186,816 ns y MX 187,528 ns. En x86-64, la lectura con inversión de 32 bits tardó 1,866 ns en C y 3,112 ns en MX. También hay casos de empate y de ventaja para C. Las seis comparaciones de la tabla aíslan el cambio dentro de MX.

## Qué cambió en el compilador

### El estado al llegar a cada operación

El [análisis de flujo](src/state_graph.hpp) construye las conexiones entre instrucciones, incluidos saltos, ramas y retornos al principio de los bucles. Una cola vuelve a visitar los puntos cuyas entradas cambian. En una unión exige que todas las rutas válidas garanticen un llenado del mismo intervalo. Conserva las posibles escrituras de cualquiera de esas rutas. El fondo efectivo es el de la ruta que ejecutó el programa.

Se sigue una región por vez. Las referencias a la base y al largo se equiparan mediante expresiones inmutables. Se resumen los efectos de las funciones llamadas y se pueden integrar directamente funciones cortas de hasta 24 instrucciones, sin bifurcaciones ni llamadas internas. Una copia o una llamada que pueda modificar la memoria sin que MX conozca su efecto exacto descarta el estado.

- Para `dot_i8(p,p,n)` se mantiene la suma de cuadrados con signo. Cada byte modificado dentro del intervalo aporta el cuadrado nuevo menos el anterior, módulo 2⁶⁴. Cuando hay varias escrituras posibles sobre el mismo byte, se toma el anterior de la memoria. Los bucles con escrituras conservan sus vueltas.
- Para `find8(p,n,b)`, MX registra las posiciones de las excepciones y lee sus valores finales. Si busca el fondo, compara el primer índice que quedó sin tocar con el primer índice modificado que contiene ese mismo valor. Si un sitio de escritura puede repetirse desde el último llenado, se conserva la búsqueda normal.
- Para cada consulta se admiten hasta 16 orígenes de llenado y un máximo de 16 bytes de escritura al sumar los anchos de las instrucciones que pueden alcanzarla. Es un límite de análisis estático. Si no hay prueba suficiente o se excede el presupuesto, se mantiene el recorrido normal. El límite de emisión cancela la transformación de la región para toda esa función.

### Componer una transición

El [compositor](src/composer.hpp) reconoce un contador de paso unitario y una variable de estado que cambia como `x = a*x + b`. Cuando la cantidad de vueltas y los coeficientes se conocen, utiliza `mundo_x::laplace::Affine::power` de [algebra.hpp](src/laplace/algebra.hpp), copia íntegra de [Laplace 132.15](https://github.com/guadalupejuan001-code/reverse-windows/blob/294a23f8f5ee7027ad35e915e80169224d5b560f/laplace-132.15/componentes/mundo-X/native/include/mundo_x/laplace/algebra.hpp), objeto Git `47c8a5a3e1b5465f1cf9135b0ae5edb7d0b6cb06`. Esta integración usa su álgebra afín de una variable.

Para coeficientes dinámicos, dos pasos consecutivos equivalen a `x = a²*x + a*b + b`. El código emitido duplica la cantidad de pasos que representa cada transformación y aplica las que indica el contador. Requiere como máximo 64 rondas para un contador de 64 bits. Cuando se reconoce una simple suma repetida, basta con `x + n*b`. Se conservan el caso de cero vueltas y el valor final del contador. Los bucles con memoria, llamadas, divisiones o control interno quedan fuera de esta regla.

### Memoria por tramos

El [intérprete](src/interpreter.hpp) admite `--sparse`. La [memoria](src/sparse.hpp) guarda el inicio y el valor de cada tramo contiguo. Un espacio uniforme con un cambio en medio se representa con tres entradas, independientemente de la longitud. En la prueba de 64 GiB lógicos, el total de cuadrados fue **618 475 290 640**. La memoria física del proceso incluye la estructura del mapa, el compilador y el intérprete. Datos muy fragmentados pueden agotar el límite de 65 536 tramos. Los objetos nativos siguen usando el búfer real del llamador.

## Cómo repetir las comprobaciones

Desde la raíz de la rama con las [herramientas de la guía](README.md).

```bash
cd mx-system
make -j2 test
make bench
./mx plan examples/laplace.mx
./mx ir examples/laplace.mx --local
./mx ir examples/laplace.mx
./mx run examples/laplace.mx ejemplo --mem=4096
./mx run examples/laplace.mx energia_delta 0 68719476736 3 30000 5 --mem=68719476736 --sparse --budget=128
./mx run examples/laplace.mx salto 1000000 7 3 7
./mx run examples/laplace.mx fijo 7 --budget=32
```

En el plan quedan cuatro productos resueltos por diferencias, una búsqueda y dos bucles compuestos. Al inspeccionar el código intermedio de `fijo` desaparece el salto de vuelta. En `observable` permanece, pues el programa escribe un byte en cada iteración. Las dos últimas órdenes devuelven **6 878 237 058 111 980 679** y **4 525 363 033 753 621 511**.

| Prueba | Resultado por arquitectura |
|---|---|
| [Rutas y escrituras](tests/paths.cpp) | 53 826 comparaciones sobre 58 programas, con 31 611 consultas verificadas adicionalmente y 16 814 errores esperados |
| [Composición](tests/composer.cpp) | 1 944 comparaciones y casos límite de 64 bits |
| [Tramos](tests/sparse.cpp) | 30 000 comparaciones con memoria densa y casos hasta el máximo de 64 bits |
| [Objetos nativos](tests/frontier.cpp) | 30 001 comparaciones de valor, error y memoria final, incluidas 2 024 excepciones previstas |
| [Referencia previa](tests/reference.cpp) | 64 815 comparaciones sobre 2 082 programas |

El análisis por grafo se usa para las consultas de memoria descritas. La lectura del texto y la emisión conservan su orden. La versión de circuitos continúa disponible con `mx xasm`. Esta revisión no modifica la máquina virtual de producción.
