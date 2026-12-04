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

Las dependencias (liquid-dsp, picotls, picoquic, GoogleTest) se compilan desde
el código fuente en `deps/` (ignorado por git), con commits fijos:

```bash
scripts/fetch_deps.sh          # una vez (~5 min)
scripts/make_certs.sh          # certificado autofirmado en certs/ (servidor QUIC)
cmake -S . -B build && cmake --build build -j
```

Del sistema solo hacen falta libbladeRF (`bladeRF-devel`), OpenSSL, ffmpeg y
cmake. Binarios principales: `rf_modem`, `capture_quic`, `receiver_nalu_quic`,
y de diagnóstico `quic_probe` e `iq_tool`.

## Cómo probar (de abajo hacia arriba)

Cada capa se prueba por separado; si algo falla arriba, se baja un escalón.
Todo corre **sin root**: cada nodo vive en su propio namespace de red/usuario
(`scripts/node.sh`), así A (10.10.1.1) y B (10.10.1.2) pueden estar en la misma
máquina con una bladeRF cada uno.

### 1. Unitarias (segundos)

```bash
ctest --test-dir build -L unit --output-on-failure
build/tests/phy_tests --gtest_filter='*FerVsSnr*'   # tabla FER vs SNR del PHY
```

Cubren VideoHeader (layout big-endian), Paketizer, nalu_parser (incluido el
troceo arbitrario del flujo de ffmpeg), NaluReorderBuffer, las colas de
prioridad del emisor y el PHY OFDM en lazo cerrado (AWGN, CFO, bloques
aleatorios, filtro de tramas propias/ajenas).

### 2. Integración sin radio (~2.5 min)

```bash
ctest --test-dir build -L integration --output-on-failure
```

`tests/integration/ladder.sh <enlace>` levanta los dos nodos, el módem y prueba
ping (56/1200/1344 B con DF), el handshake QUIC y datagramas con `quic_probe`,
y opcionalmente video (`--video SEGUNDOS`):

| enlace   | qué aísla |
|----------|-----------|
| `veth`   | solo QUIC/rutas (sin módem) |
| `null`   | TUN + módem sin DSP (paquetes IP por un socket Unix); admite `--netem` |
| `sim`    | módem completo con canal simulado (`--snr`, `--sim-args "--sim-cfo 2000 --sim-drop 0.01"`) |
| `bladerf`| las radios reales |

### 3. Por el aire (bladeRF)

Antenas en TX1 y RX1 de cada placa. A transmite en 910 MHz y recibe en 920; B
al revés. Primero el banco de tramas (sin IP), en dos terminales:

```bash
build/rf_modem --bench --node-id 1 --device '*:serial=<A>' --txfreq 910e6 --rxfreq 920e6 --txgain 45 --rxgain 30
build/rf_modem --bench --node-id 2 --device '*:serial=<B>' --txfreq 920e6 --rxfreq 910e6 --txgain 45 --rxgain 30
```

Buscar `FINAL: recibidas N/200` con FER < 10 %, `EVM` < -15 dB y `RX pico` < 0.7.
Luego la escalera completa:

```bash
RF_ARGS_A="--device *:serial=<A> --txgain 55 --rxgain 22" \
RF_ARGS_B="--device *:serial=<B> --txgain 55 --rxgain 22" \
tests/integration/ladder.sh bladerf --min-delivery 0.95 --video 20
```

Referencia (2026-12-04, dos bladeRF 2.0 micro a <1 m, antenas de 900 MHz):
handshake QUIC ~55 ms, 98-100 % de datagramas, ping 0 % de pérdida, video
640x480@15 con 449/450 cuadros decodificados. Las ganancias dependen de la
distancia y de las antenas: ajustar con `--bench`.

Video del emisor configurable por entorno: `VIDEO_INPUT_URL`,
`VIDEO_INPUT_FORMAT` (p. ej. `lavfi` + `testsrc=size=640x480:rate=15`),
`VIDEO_INPUT_DURATION`, `VIDEO_SLICE_MAX_SIZE=1100` y `VIDEO_INTRA_REFRESH=1`.
`ladder.sh --video` respeta `VIDEO_INPUT_FORMAT`/`VIDEO_INPUT_URL` (p. ej.
`VIDEO_INPUT_FORMAT=mov VIDEO_INPUT_URL=clip.mp4`); el PSNR solo se calcula
para archivos y lavfi. Los errores de ffmpeg aparecen en la salida del emisor.
Receptor sin pantalla: `RECEIVER_NO_PLAY=1`, `RECEIVER_OUTPUT=archivo.h264`.
Trazas de picoquic: `QUIC_TEXTLOG=archivo` o `QUIC_QLOG_DIR=dir`.

### Problemas de hardware conocidos

- **Firmware 2.4.0 / FPGA 0.15.3**: las ráfagas TX con `BLADERF_META_FLAG_TX_NOW`
  salen corruptas (EVM ~ -6 dB sin importar la SNR). `rf_modem` usa ráfagas con
  timestamp (`--tx-mode timed`, default). Conviene actualizar firmware/FPGA.
- Una antena o cable defectuoso parece un fallo de protocolo: si un sentido
  funciona y el otro no, intercambiar antenas y ver si el fallo las sigue.
- Si una placa cambia de bus USB (re-enumeración), `bladerf_open` falla con
  "No devices available" o "I/O failure": desconectar y volver a conectar.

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
