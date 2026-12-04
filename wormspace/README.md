# Wormspace · Mundo X · v0.1

Aplicación Android independiente. No modifica REVERSE Windows, Éter x86, QRAM
ni el núcleo InfiniteCore existente.

## Proyección por semillas

El operador nativo reutilizable vive en
native/include/mundo_x/wormspace_seed.hpp. Implementa el enfoque de regla
primero de Inverse Ether Memory aplicado a archivos clásicos: un estado por
bloque (256 KiB), reglas constantes/periódicas/afines, generador contrabalanceado
de 64 bits invertible, y excepciones exactas. Recupera candidatos de semilla a
partir de palabras del origen e inspecciona todos los bytes antes de elegirlos.
Los bloques que no coinciden usan referencia dentro de la sesión, zlib o
literal. No supone que todo archivo arbitrario tenga una semilla corta.
El generador no es criptográfico ni es una fuente de claves. El operador es
clásico y no usa la simulación Clifford de InfiniteCore, amplitudes, una QPU o
entrelazamiento entre teléfonos; es un nuevo módulo del motor Mundo X.

## Prueba real entre dos dispositivos

Instalar la misma APK en ambos teléfonos Android 8+.
Conectarlos al mismo Wi-Fi o hotspot, sin aislamiento entre clientes.
En B pulsar Crear invitación y compartir privadamente WSP1:IPv4:puerto:secreto.
En A pegarla. Elegir archivo y enviar, o Enviar prueba por semilla (16 MiB).
B materializa los bloques, verifica tamaño y SHA-256 y permite guardar con
el selector de documentos Android. A no anuncia éxito sin recibir el ACK del
hash. Ambos muestran bytes originales, bytes de registros y bytes totales
del protocolo TCP de aplicación (ida/vuelta, incluye autenticación y ACK;
excluye cabeceras TCP/IP, retransmisiones y Wi-Fi), además de duración.
Al guardar se relee el documento para verificar nuevamente su SHA-256.
La prueba por semilla genera datos con un origen conocido; no representa
la compresión de archivos aleatorios.

## Transporte y límites

Protocolo WORMSP01 sobre TCP IPv4 local. Token aleatorio de 256 bits, invitación
privada de un uso, pruebas HMAC-SHA256 mutuas con desafíos aleatorios y claves
AES-256-GCM separadas por dirección; contador de trama como nonce y AAD.
La semilla del generador no es el token de seguridad. No compartir invitaciones
públicamente. SHA-256 confirma identidad de contenido con el emisor autenticado,
no la procedencia o firma de terceros. No se exponen directorios, no se usa
nube ni servidor externo. Se mantiene la aplicación abierta; no hay servicio
en segundo plano ni reanudación tras desconexión. Máximo 64 GiB, tamaño conocido;
requiere espacio de archivo temporal y de destino. Una transferencia fallida
descarta su temporal. Un error de guardado puede dejar un documento incompleto
en el destino; el original temporal verificado se conserva mientras siga
abierta la actividad. La invitación caduca tras 180 s si nadie conecta.
La red local puede rechazar conexiones por aislamiento o reglas del router.
No hay medición física entre dos teléfonos en CI.

## Construcción

Desde el repo, Linux x86-64, JDK 17/21, g++ y Android SDK 35, Build Tools 35.0.0,
NDK 27.2.12479018. Ejecutar bash wormspace/scripts/test-host.sh y después
bash wormspace/scripts/build-apk.sh con ANDROID_HOME apuntando al SDK.
No Gradle ni dependencias externas de Java. Se incluye arm64-v8a, armeabi-v7a,
x86_64. La APK se firma con una clave de desarrollo desechable en cada build;
no implica compatibilidad de actualización entre compilaciones. No se publica
la clave privada. GitHub Actions ejecuta las pruebas de C++/JNI y conexiones
TCP reales de loopback (emisor y receptor independientes, no dos teléfonos)
antes de compilar, firmar y publicar artefactos. Pruebas negativas: token
incorrecto, hash final incorrecto y referencia inválida.
