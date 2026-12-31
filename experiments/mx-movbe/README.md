# MOVBE en MX sobre ARM64

**En este servidor, la traducción experimental de MX mantuvo el tiempo de la VM para MOVBE.** En las seis variantes, la diferencia entre las medianas fue inferior a 0,27 %. No se demostró una aceleración de la VM.

[Registro de GitHub Actions](https://github.com/guadalupejuan001-code/mundo-X/actions/runs/52883876407/job/163718983338) · [Código ejecutado](https://github.com/guadalupejuan001-code/mundo-X/commit/eef85a1adde11103390915e181bbd261fd26102b) · [Muestras individuales](MUESTRAS.md)

Servidor ARM64 Neoverse-N2, Ubuntu 24.04, GCC 13.3.0. Se conserva el emisor de la VM para todo excepto la inversión de bytes. La alternativa experimental convierte las puertas MX en una sola instrucción de inversión, de la misma familia que ya usa la VM. La carga y la escritura necesitan instrucciones adicionales.

| Operación en la VM | Emisor de referencia (ns) | Emisor con MX (ns) | Cambio del tiempo |
|---|---:|---:|---:|
| Lectura de 16 bits | 15,85485 | 15,85390 | −0,01 % |
| Escritura de 16 bits | 15,88230 | 15,86345 | −0,12 % |
| Lectura de 32 bits | 15,85725 | 15,86495 | +0,05 % |
| Escritura de 32 bits | 15,87425 | 15,85245 | −0,14 % |
| Lectura de 64 bits | 15,85260 | 15,81080 | −0,26 % |
| Escritura de 64 bits | 15,90570 | 15,92265 | +0,11 % |

Estos son tiempos por vuelta del bucle de prueba. Los decimales permiten reproducir las diferencias y no indican precisión física del reloj. Se registró la emisión de las seis formas por cada ruta. En el control de cadenas y MOVBE, cada ruta completó 25 369 casos con 0 discrepancias frente a la referencia, incluidas 212 situaciones con fallo de página.

## Coste del simulador de circuitos

| Bits | CX | Entradas comprobadas | Solo puertas, mediana (ns) | XASM completo, media (ns) | Plantilla ARM |
|---:|---:|---:|---:|---:|---|
| 16 | 24 | 65536 | 1137,65 | 27035,1 | `rev16 w0, w0` |
| 32 | 48 | 512 | 4252,43 | 54503,6 | `rev w0, w0` |
| 64 | 96 | 512 | 16938,20 | 117300,0 | `rev x0, x0` |

Las 66 560 entradas dieron el resultado esperado. La comprobación de 16 bits es exhaustiva. Para 32 y 64 bits se usaron muestras y una verificación simbólica de la red. Esta segunda tabla mide una simulación de puertas en un registro de qubits. Es una carga distinta de la primera tabla, que mide el bucle virtual con acceso a memoria. El coste de compilar MX queda fuera de ambas mediciones.

## Qué se midió

Los tres programas [movbe16.mx](movbe16.mx), [movbe32.mx](movbe32.mx) y [movbe64.mx](movbe64.mx) intercambian bytes mediante puertas CX. Se probaron dos formas de ejecutar el cálculo.

1. **Simulación del circuito.** El compilador actual genera XASM. [verificar.cpp](verificar.cpp) comprueba cada entrada mediante el intérprete real. El tiempo de las puertas excluye la preparación, la lectura y el análisis del texto. Se usan cinco lotes de 1 001 inversiones tras el calentamiento. La columna XASM completo también incluye el procesamiento del texto, la inicialización y las consultas de salida.
2. **Traducción experimental.** [emitir.cpp](emitir.cpp) calcula los bits de entrada que contribuyen por XOR a cada bit final. Solo acepta redes de CX. Si una fila no coincide con la inversión de bytes, rechaza el circuito. Así se comprueban las 16, 32 o 64 filas sin enumerar todas las palabras de 64 bits. Una prueba negativa elimina un intercambio y debe fallar. Con una red válida emite una plantilla de instrucción ARM64. El ensamblador de la máquina produce las palabras que recibe la VM.

## Comparación en la VM

[ejecutar.sh](ejecutar.sh) lee la [revisión de referencia de la VM](https://github.com/guadalupejuan001-code/reverse-windows/commit/77e83cb85d36437c7a28cc09c5bc96e7eac34bb0) y su base fija en almacenamiento temporal. Verifica las fuentes restauradas y registra una segunda revisión local con la instrumentación. La copia se borra al terminar. El trabajo tiene permisos de lectura y no publica nada en el repositorio de la VM.

En un único ejecutable se alterna entre la emisión habitual del intercambio de bytes y la plantilla obtenida desde MX. El emisor conserva en ambas variantes la decodificación, la traducción de direcciones, la memoria y los registros de la VM. La elección se hace al generar el bloque. [preparar.py](preparar.py) añade las formas necesarias al banco original y registra cuándo se alcanza la ruta de emisión. [comparar.py](comparar.py) comprueba las marcas, la coincidencia con la referencia y los tiempos.

Cada caso mide 200 000 vueltas con acceso repetido a la misma dirección en una página de datos variados. Incluye la instrucción huésped y el control del bucle. Se descarta el calentamiento y se toman cinco muestras en cada una de seis sesiones por variante, alternando el orden. La tabla utiliza las medianas de las 30 muestras. La variación es 100 × (MX / base − 1). Un valor negativo indica menos tiempo.

La [medición histórica](https://github.com/guadalupejuan001-code/reverse-windows/actions/runs/52680302782/job/163032505554) elegía el mejor de cinco tiempos y cronometraba dos formas de MOVBE. La referencia principal aquí es la ejecución alternada en el mismo servidor, con las mismas reglas para las dos rutas.

## Cómo repetirlo

En un equipo Linux ARM64 con Git, Python 3, GCC, CMake, Ninja y las dependencias indicadas en el [flujo](../../.github/workflows/mx-movbe-arm64.yml), desde la raíz de esta rama, ejecutar lo siguiente.

```bash
cd experiments/mx-movbe
bash ejecutar.sh
```

Con `bash ejecutar.sh --solo-mx` se omite la descarga y la comparación de la VM. Las mediciones de este experimento no predicen por sí solas el rendimiento en Android o durante un arranque de Linux. El traductor es específico para esta permutación y queda separado del compilador principal.
