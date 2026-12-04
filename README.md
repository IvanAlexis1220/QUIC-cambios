# video_protocol_cpp

Traducción a C++17 del pipeline de transmisión de video (captura con ffmpeg,
parsing de NALUs H.264, fragmentación, priorización y transporte UDP) que
tenías en Python. Es la base sobre la que después vas a montar QUIC
multipath (picoquic, en C) por debajo del transporte.

## Estructura

```
include/            Headers (.h) — la interfaz pública de cada módulo
src/                 Implementaciones (.cpp)
  priority_classifier.*   -> priority_classifier.py
  nalu_parser.*           -> nalu_parser.py
  packetizer.*            -> packetizer.py
  video_header.*          -> video_header.py
  packet_scheduler.*      -> packetScheduler.py
  transport.h              -> transport.py (interfaz abstracta)
  udp_transport.*          -> udp_transport.py
  sender_metrics.*         -> sender_metrics.py
  receiver_metrics.*       -> reciever_metrics.py
  ffmpeg_video_source.*    -> ffmpeg_video_source.py
  capture.cpp              -> capture.py (main del emisor)
  receiver_nalu.cpp        -> reciever_nalu.py (main del receptor)
  test_scheduler.cpp       -> test_scheduler.py
CMakeLists.txt
```

## Compilar

```bash
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
make -j
```

Esto genera tres binarios: `capture`, `receiver_nalu` y `test_scheduler`.
(Ya se compiló y se verificó con g++ directamente en este entorno, sin
warnings con `-Wall`; solo falta `cmake` instalado en tu máquina de
desarrollo para usar el CMakeLists tal cual.)

## Decisiones de traducción a tener en cuenta

- **`VideoHeader::to_bytes`/`from_bytes`**: replica exactamente el layout de
  `struct.pack('!IIHHBBQH', ...)` de Python (big-endian, 24 bytes). Se
  implementó un `hton64`/`ntoh64` manual porque Linux no trae `htonll`
  estándar sin cabeceras extra.
- **`FfmpegVideoSource` / `ffplay` en el receptor**: en vez de `popen`, se usa
  `fork` + `pipe` + `execlp` directamente, así tienes control fino de los
  file descriptors — esto es justo el patrón que vas a reutilizar para el
  proceso o hilo que hable con la capa QUIC en C.
- **`Transport`**: se dejó como interfaz abstracta igual que en Python. La
  idea es que crees una `QuicMultipathTransport : public Transport` que por
  dentro llame a funciones `extern "C"` expuestas por tu capa C de picoquic.
- El *bug* original en `capture.py` (el loop no rompe cuando `read_chunk`
  regresa vacío/EOF) se mantuvo tal cual para no cambiar el comportamiento;
  ahora se puede parar limpiamente con Ctrl+C (`SIGINT`) gracias al flag
  `g_stop`, igual que hacía el `except KeyboardInterrupt` en Python.

## Siguiente paso: integración con picoquic (C) + multipath

Estructura sugerida para cuando agregues la capa QUIC:

```
quic/                        <- código C puro (picoquic)
  quic_multipath.h            (API extern "C": open, send, recv, close, add_path...)
  quic_multipath.c
transport/
  quic_transport.h/.cpp       <- clase C++ QuicMultipathTransport : public Transport
                                  que envuelve las llamadas a quic_multipath.h
```

`QuicMultipathTransport::send_packet` recibiría el mismo `NALUPacket` que
`UdpTransport::send_packet` recibe hoy, así todo lo demás (packetizer,
scheduler, métricas, capture.cpp) no se toca — solo cambias qué
implementación de `Transport` se instancia en `main()`. Este es exactamente
el punto de extensión que ya está preparado en este proyecto.
