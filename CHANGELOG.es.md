# Changelog

[English](CHANGELOG.md) · [Bahasa Indonesia](CHANGELOG.id.md) · [Español](CHANGELOG.es.md) · [Português](CHANGELOG.pt.md)

Qué cambió en cada lanzamiento público de THPS4 Android, el más reciente primero.

## 1.2.1 - 29 de diciembre de 2026

- **Relación de aspecto 4:3 corregida.** Elegir 4:3 ahora da una imagen 4:3 real en lugar de una imagen panorámica aplastada. Reinicia el juego una vez después de cambiar la relación de aspecto.

## 1.2.0 - 7 de diciembre de 2026

- **Modelos 3D personalizados para los packs de personajes.** Un pack puede traer su propio modelo para cada parte del skater: cabeza, torso, piernas, cuerpo, zapatos y la forma de la tabla. El skater original nunca se toca.
- **Texturas que se quedan.** Los packs pueden apuntar la textura de repintado de un skater original a su propio arte con head_texture, shirt_texture, pants_texture y shoes_texture.
- **Convertidor de modelos OBJ.** tools/model_converter.py convierte un OBJ de Wavefront en un modelo del juego, con grupos de huesos para la animación y horneado de texturas PNG. Ver docs/MODS.md.
- **Mods de ejemplo incluidos.** ModPohonSawit.zip es una palmera skater sobre una balsa de troncos; ModContohLengkap.zip muestra texturas arcoíris numeradas, un cuerpo remodelado y una voz de skater personalizada. Ambos traen su propia guía dentro.

## 1.1.0 - 30 de noviembre de 2026

- **Español y portugués de Brasil.** Todo el juego, los 2.632 textos, más el panel y el launcher, ahora hablan español y portugués de Brasil junto al inglés y el indonesio.
- **Textos de nivel traducidos.** Los diálogos, nombres y descripciones de objetivos de cada nivel, 610 textos, también están traducidos.
- **Todos los ajustes viven dentro del juego.** Ajustes del Port en el menú de opciones guarda gráficos, controles, asignación de botones, diseño táctil, música, trucos y acerca de, en sus propios submenús.
- **Jugar en línea desde el menú del juego.** Crea o únete a una sala con nombre antes de elegir tu skater, con opción de Servidor o LAN. Sin escribir direcciones.
- **System Link, hasta 8 jugadores** por LAN y Wi-Fi. El invitado pulsa Start una vez y entra directo al nivel del anfitrión.
- **Pensado para teléfonos débiles.** Un preset de gama baja, resolución dinámica y límite de 90 FPS.
- **Registro de cierres.** Si el juego se cierra solo, primero escribe un registro en thps4.log.
- **Las copias reempaquetadas ya no arrancan.** El juego comprueba su propia firma al iniciar y se detiene si no es la oficial.

## 1.0.3 - 19 de noviembre de 2026

- **Desbloquear todos los niveles funciona.** Ahora activa el mismo interruptor que el código de trucos del propio juego.
- **Trucos nuevos: dinero infinito y puntos Pro completos.** El dinero se mantiene en 999.999 y los puntos Pro en los 190 completos. Las elecciones se guardan.
- **Los controles táctiles se comportan en partidas de 2 jugadores.** Los botones en pantalla se quedan para el jugador que los necesita, cada uno con su propia transparencia.
- **El ratón es un stick derecho de verdad**, con movimiento capturado y control de sensibilidad.
- **El panel se desplaza y navega** como debe, también con mando.
- **Las actualizaciones se descargan dentro del launcher**, con barra de progreso y velocidad en vivo, y luego pasan al instalador del teléfono.

## 1.0.2 - 19 de noviembre de 2026

- **El 2P en línea ya no se divide a mitad de sesión.** El juego espera al otro teléfono en vez de adivinar sus entradas. Una sesión solo termina tras 20 segundos de silencio, y el panel dice por qué.
- **Invitar a jugar es un toque.** Botones de copiar para tu código de anfitrión y tu IP, y un botón de pegar donde introduces un código.
- **El modo 30 FPS mantiene la velocidad del juego.** El límite frena lo que llega a la pantalla, no el juego. El medidor de FPS cuenta los frames que llegan a la pantalla.
- **Los ajustes de trucos se guardan** entre sesiones.

## 1.0.1 - 19 de noviembre de 2026

- **Corregida la pantalla negra en teléfonos con Vulkan 1.1**, por ejemplo el Galaxy S9. El renderizador exigía una función de Vulkan 1.2 que nunca usaba; ahora se queda en la base Vulkan 1.1.

## 1.0.0 - 19 de noviembre de 2026

Primer lanzamiento público.

- El juego completo: carrera, free skate, create-a-skater, 2P en pantalla dividida. Los datos del juego no están incluidos; el port lee tus propios datos o ISO desde la carpeta THPS4.
- **Launcher: importar ISO** encuentra un ISO en tu almacenamiento y lo mueve a la carpeta THPS4.
- **Ajustes del Port dentro del juego**, en el menú de opciones propio: gráficos, idioma, créditos.
- **Traducción completa al indonesio**, 2.632 textos, más inglés.
- Panel de ajustes y overlay de rendimiento (L3+R3): FPS, GPU, CPU, RAM, batería.
- Soporte de mods: packs de personajes, packs de texturas, música personalizada.
- Panel de trucos con los 19 trucos del propio juego más desbloqueos extra.
- Protección de partidas: las partidas hechas con un skater de mod siguen cargando después de quitar el mod.
- Multijugador System Link más 2P en línea experimental.
