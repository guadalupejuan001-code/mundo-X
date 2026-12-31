# MX Sistemas 0.1 · resultados de validación

[Revisión probada](https://github.com/guadalupejuan001-code/mundo-X/commit/6e0b7f8f750683ec24bf2745c755fb3191fa233d) · [Ejecución completa](https://github.com/guadalupejuan001-code/mundo-X/actions/runs/52909359359) · [Guía del lenguaje](README.md)

## Qué muestran las pruebas

En ARM64, cuando el programa escribió un mismo byte en 4 096 posiciones y luego sumó sus cuadrados, MX conservó la escritura y sustituyó el recorrido posterior por una multiplicación. Terminó en 39,93 ns. La versión de C que volvió a recorrer los datos tardó 338,77 ns. C con la misma fórmula tardó 40,04 ns.

En el producto INT8 sobre datos variados, MX usó SDOT en ARM64. La diferencia entre MX y C con SDOT explícito fue del 0,2 %. En el servidor x86-64, MX tardó un 9,2 % más que C en el producto punto. La ventaja depende del trabajo y de las optimizaciones que aplica cada compilador.

## Tiempos por llamada

Son medianas de dieciséis rondas. Un cociente mayor que uno significa que MX tardó menos que la referencia elegida. La última columna cuenta las rondas con menor tiempo para MX. Los decimales sirven para reproducir los cocientes y no describen la resolución del reloj.

### [Neoverse-N2](https://github.com/guadalupejuan001-code/mundo-X/actions/runs/52909359359/job/163802801673)

| Operación y referencia | C (ns) | MX (ns) | Tiempo C / MX | Rondas más rápidas de MX |
|---|---:|---:|---:|---:|
| Leer e invertir 32 bits | 1,768 | 1,770 | 0,999 | 6/16 |
| Invertir y guardar 64 bits | 1,769 | 1,769 | 1,000 | 5/16 |
| Producto INT8, C con bucle | 663,803 | 186,638 | 3,557 | 16/16 |
| Producto INT8, C con SDOT | 186,920 | 187,293 | 0,998 | 5/16 |
| Buscar un byte ausente | 116,491 | 116,254 | 1,002 | 14/16 |
| Llenar y buscar, C con memchr | 136,938 | 24,813 | 5,519 | 16/16 |
| Llenar y buscar, C con la regla | 27,406 | 24,818 | 1,104 | 16/16 |
| Llenar y sumar cuadrados, C con bucle | 338,765 | 39,931 | 8,484 | 16/16 |
| Llenar y sumar cuadrados, C con la regla | 40,040 | 39,888 | 1,004 | 14/16 |

### [AMD EPYC 9V45 96-Core Processor](https://github.com/guadalupejuan001-code/mundo-X/actions/runs/52909359359/job/163802802154)

| Operación y referencia | C (ns) | MX (ns) | Tiempo C / MX | Rondas más rápidas de MX |
|---|---:|---:|---:|---:|
| Leer e invertir 32 bits | 1,646 | 1,645 | 1,001 | 10/16 |
| Invertir y guardar 64 bits | 1,644 | 1,642 | 1,001 | 9/16 |
| Producto INT8, C con bucle | 152,878 | 166,947 | 0,916 | 0/16 |
| Buscar un byte ausente | 18,245 | 18,221 | 1,001 | 10/16 |
| Llenar y buscar, C con memchr | 65,609 | 28,238 | 2,323 | 16/16 |
| Llenar y buscar, C con la regla | 28,283 | 28,208 | 1,003 | 12/16 |
| Llenar y sumar cuadrados, C con bucle | 76,339 | 29,612 | 2,578 | 16/16 |
| Llenar y sumar cuadrados, C con la regla | 27,856 | 29,661 | 0,939 | 0/16 |

## Cómo se comparó

- [Referencia en C](tests/comparador.c) y [programa en MX](examples/vm.mx) con Clang 18.1.3, O3, código independiente de posición, objetos separados, sin LTO. Las dos versiones comprueban límites y tienen la misma interfaz. ARM64 usa `-march=armv8.2-a+dotprod` y x86-64 usa `-march=native`.
- [El banco](tests/speed.cpp) hace dos rondas previas, alterna cuál programa va primero en las siguientes dieciséis y verifica las sumas de resultados y todos los bytes finales. Se divide el tiempo de cada lote por su número de llamadas. Los registros de GitHub contienen las muestras `RAW`.
- Las lecturas y escrituras toman 1 000 000 de llamadas por ronda. Se usan 5 000 para el producto punto de 8 192 elementos, 100 000 para buscar, 80 000 para llenar y buscar y 30 000 para llenar y sumar cuadrados. En estas últimas tres tareas el intervalo tiene 4 096 bytes. La dirección inicial varía entre los primeros 32 bytes de un búfer de 64 KiB. La memoria es reutilizada y puede permanecer en caché.
- Se midieron funciones nativas aisladas. No se incluyeron la compilación, la decodificación x86, la memoria de la VM de producción ni el arranque de Linux. Los tiempos no son comparables directamente con los del bucle de MOVBE del proyecto anterior.
- En cada prueba de uniformidad la ruta C con regla expresa a mano la equivalencia que deduce MX. Esta comparación controla el coste de generar la operación simplificada. La variante de bucle expresa el trabajo inicial. En los dos casos se escribe el búfer y se compara con MX.
- Los resultados corresponden a una ejecución por arquitectura en servidores compartidos y no establecen un orden universal entre lenguajes. Los servidores x86-64 cambiaron de modelo respecto de [la prueba previa](https://github.com/guadalupejuan001-code/mundo-X/actions/runs/52909073184), por lo que no se puede atribuir un cambio entre ejecuciones exclusivamente al código.

## Validación por arquitectura

| Conjunto | Controles | Resultado |
|---|---:|---|
| Sintaxis | 104 | 34 aceptaciones y 70 rechazos previstos |
| MXIR original frente al optimizado | 64 815 | 2 082 programas y 0 diferencias |
| Pruebas nativas por configuración | 80 985 | 65 536 entradas exhaustivas de 16 bits, 5 231 trampas esperadas |
| Aritmética nativa | 72 181 | 2 426 errores de memoria y 429 aritméticos esperados |
| Memoria por excepciones frente a un arreglo ordinario | 50 000 iteraciones | 0 diferencias |

El banco nativo se ejecutó con y sin las optimizaciones de MXIR en ambos servidores y además con SDOT en ARM64. Se comprobaron solapamientos, direcciones desalineadas, longitudes vacías, valores extremos, accesos inválidos, la propagación de errores y productos de hasta 1 048 577 elementos. Los casos repetidos entre configuraciones no se suman como casos únicos.

## Límites de la representación por reglas

La demostración de 64 GiB registra **un fondo y tres excepciones** en una tabla de 72 bytes. El tamaño lógico se conserva en la cabecera. El resto del proceso y el código consumen memoria adicional. Una cuarta excepción necesita una tabla mayor. Se verificó que el programa devuelve un error sin corromper las tres anteriores, que recupera espacio al restablecer un valor y que responde igual que una memoria densa en el conjunto de prueba pequeño.
