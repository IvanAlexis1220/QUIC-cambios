# Auditoría técnica — enlace bladeRF 2.0 micro a 5 m (OFDM + TUN + QUIC + H.264)

Fecha: 2026-12-03 · Alcance: `rf_modem.cpp`, `capture_quic.cpp`, `receiver_nalu_quic.cpp`, `src/*`, `include/*`, `CMakeLists.txt`.

**Archivos entregados:**
- Código corregido aplicado en el árbol.
- Originales en `audit_backup_2026-12-03/`.
- Parche unificado `auditoria_5m.patch` (14 archivos; `patch -p1 --dry-run` aplica limpio sobre los originales).

**Verificación hecha:** todos los `.cpp` compilan con `clang++ -std=c++17 -Wall -Wextra -fsyntax-only` y **0 warnings**. Se usaron stubs mínimos de `libbladeRF.h`, `picoquic.h` y cabeceras Linux, porque en esta Mac no hay Linux, libbladeRF ni picoquic. Con eso queda comprobada la sintaxis y los tipos en C++. **No** quedan comprobadas las firmas reales de picoquic/libbladeRF ni el comportamiento en hardware (ver §5).

---

## 1. Tabla de hallazgos

Las líneas son las del archivo **original** (`audit_backup_2026-12-03/`).

| # | Sev. | Archivo:línea | Problema | Por qué fallaría a 5 m | Estado |
|---|---|---|---|---|---|
| 1 | **Crítico** | `src/ffmpeg_video_source.cpp:27-31, 87` | Usa `config::VIDEO_BITRATE_KBPS / VIDEO_GOP_FRAMES / VIDEO_WIDTH / VIDEO_FPS` y el miembro `eof_`, que **no existen** en `config.h` ni en `ffmpeg_video_source.h` (versiones desincronizadas). | `capture` y `capture_quic` **no compilan**: no hay emisor. Lo confirmé compilando el original. | Corregido |
| 2 | **Crítico** | `rf_modem.cpp:95,161-162` | Sin `--txfreq/--rxfreq`, TX = RX = 915 MHz → modo half-duplex **por defecto**. Si ambos nodos se lanzan con `--freq 915e6`, video A→B y ACKs B→A comparten canal. | Colisiones de los ACKs de QUIC con el video. El CC interpreta las colisiones como congestión y el throughput se desploma. | Ahora es **error** salvo con `--half-duplex` explícito |
| 3 | **Alto** | `rf_modem.cpp:536-540` | En half-duplex el RX se silencia solo 5 ms tras `bladerf_sync_tx()`. Pero esa llamada vuelve al **copiar** al buffer, no al emitir: en vuelo podían quedar 16×8192 muestras (65 ms). | El nodo decodifica **su propia trama** y la reinyecta a su TUN como paquete "martian". Además su energía activa el carrier sense, lo que provoca auto-diferimiento y caída de throughput. | Silencio = ráfaga + pipeline TX + 2 ms. **Además**, filtro por `node_id` en la cabecera |
| 4 | **Alto** | `rf_modem.cpp:433-451, 476` | Cabecera de usuario de 8 B en ceros y `header_valid` ignorado. Se aceptaba cualquier trama con CRC válido. | Sin forma de distinguir tramas propias, de otro enlace (rf1) o de otro grupo del laboratorio en la misma banda. | Cabecera `RFM` + versión + `node_id`. Se descartan las propias y las ajenas |
| 5 | **Alto** | `src/quic_multipath_transport.cpp:199-204`, `quic_multipath_receiver.cpp:45-49` | CC por defecto de picoquic (NewReno): cada CRC fallido del módem, que es pérdida **no congestiva**, reduce la ventana a la mitad. | Ante fallos de CRC esporádicos, la ventana se queda pequeña. La cola de 96 datagramas se llena y se descartan NALUs aunque el aire esté libre. | BBR en ambos extremos |
| 6 | **Alto** | `include/quic_config.h:97` + `ffmpeg_video_source.cpp:28` | VBV = bitrate/2 → una IDR de hasta ~34 datagramas ≈ 280 ms de aire. `MAX_AGE_NORMAL_MS = 250`. | Los P que siguen a **cada** IDR caducan en cola. Perder un P rompe la referencia del resto del GOP (2 s de artefactos cada 2 s). | VBV 200 kbit (IDR ≈ 21 datagramas ≈ 180 ms) y `MAX_AGE_NORMAL_MS = 400` |
| 7 | **Medio** | `rf_modem.cpp:93,140,306-307,349-354` | `--channel 1` fija LO y ganancia en TX2/RX2, pero el layout `BLADERF_*_X1` **siempre** hace streaming del canal 0. | Enlace muerto sin ningún error visible. | Se rechaza `--channel ≠ 0` |
| 8 | **Medio** | `rf_modem.cpp:344-354` | Buffers TX de 8192 muestras. Cada ráfaga se rellena con ceros hasta completar el buffer en curso. | Un ACK de ~60 B ocupa **4.10 ms** de aire en vez de 1.02 ms (4× en el sentido B→A). | TX: 32×2048 (16 transfers). RX sin cambios |
| 9 | **Medio** | `rf_modem.cpp:107-108,116` | `txscale 0.3`: RMS por componente 0.21, picos OFDM de 4.5σ ≈ 0.95 → recortes esporádicos. `rxgain 30`: figura de ruido del AD9361 peor a baja ganancia. | EVM degradado por recorte y SNR marginal (ver §2.1). La señal **no satura** el RX con estas ganancias. | `txscale 0.25`, `txgain 25`, `rxgain 50`. Se imprimen EVM/RSSI/CFO para calibrar |
| 10 | **Medio** | `include/quic_config.h:63-64`, `rf_modem.cpp:687` | FDD 915/920 MHz (5 MHz). Las antenas TX/RX de la misma placa están a centímetros. | La fuga del TX propio llega 20–30 dB **por encima** de la señal del otro nodo; con 5 MHz el filtro analógico rechaza menos. | 910/920 MHz (10 MHz) y aviso si < 5 MHz. Aviso de banda ISM |
| 11 | **Medio** | `capture_quic.cpp:88-90`, `src/capture.cpp:47-48` | No se sale del bucle si ffmpeg termina. Además, si la conexión QUIC se cierra, se sigue capturando y descartando. | Bucle activo al 100 % de CPU con el mensaje "EOF" repetido. El emisor queda zombi sin avisar. | `eof()` + `connection_alive()` |
| 12 | **Medio** | `CMakeLists.txt:71-76,139-147` | `FATAL_ERROR` si falta picoquic, lo que impide compilar `rf_modem`. La ruta de liquid es fija (`build-install`) y `picotls-fusion` es obligatorio (no existe en arm64). | En el nodo arm64 (OrbStack) no se puede compilar ni el módem. | QUIC opcional, `find_path`/`find_library` con avisos, fusion/minicrypto opcionales |
| 13 | **Bajo** | `src/quic_multipath_transport.cpp:199-204` | No se anuncia `max_packet_size`: picoquic hace PMTUD hasta 1440 B UDP (1468 B IP). | Con DF activo, los probes > 1400 fallan con `EMSGSIZE` en silencio. Es inofensivo pero confunde los logs. | `tp.max_packet_size = 1372` y `sendto` registra errores |
| 14 | **Bajo** | `src/quic_multipath_transport.cpp:214-222` | Si rf1 no existe con multipath activo, el fallo **no es fatal**, pero `secondary_enabled_` seguía en true. | Las teclas 2/3 quedaban "esperando confirmación" para siempre. Con `ENABLE_MULTIPATH=false` (estado actual) rf1 nunca se toca: no hay fallo. | Se desactiva el secundario y se avisa si la interfaz no existe |
| 15 | **Bajo** | `src/quic_multipath_receiver.cpp:199-203` | Cola de datagramas recibidos sin límite. | Memoria creciente si ffplay o el disco se atrasan. | Tope de 2048, se descarta lo más viejo y se cuenta |
| 16 | **Bajo** | `receiver_nalu_quic.cpp:314,376,422-428` | Todo el video se acumula en `std::vector` en RAM y se escribe al final. | Memoria sin límite. Se pierde todo si el proceso muere por una señal no capturada (SIGTERM no estaba manejada). | Escritura incremental + SIGTERM |
| 17 | **Bajo** | `include/quic_config.h:115` | `RX_IDLE_TIMEOUT_MS = 5000`. | Un desvanecimiento de 5 s (alguien cruza el haz) termina el experimento. | 15 s |
| 18 | **Bajo** | `src/receiver_metrics.cpp:38-39,89` | `total_nalus_` sumaba 1 por **fragmento**. Además, underflow si había duplicados. | Métrica de NALUs inflada. | Corregido |
| 19 | **Bajo** | `src/quic_multipath_transport.cpp:470-482` | `send_single_header` ignora `MAX_PENDING_DATAGRAMS`. | Cola sin límite si se usa. | Corregido |
| 20 | **Bajo** | `src/ffmpeg_video_source.cpp:142-147` | `waitpid` bloqueante sin límite tras SIGTERM. | Cuelgue al cerrar si ffmpeg no termina. | 2 s y luego SIGKILL |
| 21 | Bajo (no corregido) | `src/video_header.cpp:7-11` | `hton64` intercambia mitades también en hosts big-endian. | Irrelevante: arm64 y x86_64 son little-endian. | Documentado |
| 22 | Info (no corregido) | `liquid-dsp/config.h` | El liquid-dsp del repo está configurado para x86_64 con AVX/AVX2. | No compila tal cual en el nodo arm64. | Reconfigurar allí o usar `libliquid-dev` |

**Revisado y sin defectos:** orden de locks `quic_mutex_ → send_mutex_` (sin inversión), cola RX→DSP del módem, cierre de bladeRF/TUN/liquid tras `join`, `fork`+`exec` de ffmpeg (argumentos construidos antes del `fork`), FfplayWriter con SIGPIPE ignorado, reorder buffer, packetizer (1176 + 24 = 1200 B exactos).

---

## 2. Cálculos físicos

### 2.1 Presupuesto de potencia a 5 m

Supuestos, a validar en el laboratorio (±10 dB):
- **TX:** P_TX,FS ≈ (txgain − 58) dBm, es decir, ≈ +8 dBm con txgain 66.
- **Backoff OFDM:** 20·log10(txscale), porque la salida de liquid tiene RMS complejo ≈ 1.
- **Antenas:** 2 dBi cada una.
- **RX:** fondo de escala del ADC ≈ (−5 − rxgain) dBm.
- **FSPL** = 20·log10(d) + 20·log10(f) − 147.55: **45.66 dB @ 915 MHz** y **54.18 dB @ 2.44 GHz**.

| Config (tx/rx/scale) | P_TX media | P_RX @915 | Nivel en ADC (RMS) | Pico (+10 PAPR, +6 multipath) | Diagnóstico |
|---|---|---|---|---|---|
| 30 / 30 / 0.3 (original) | −38.5 dBm | −80.2 dBm | −45 dBFS | −29 dBFS | No satura. SNR marginal (figura de ruido alta a baja ganancia) |
| 40 / 40 / 0.3 | −28.5 dBm | −70.2 dBm | −25 dBFS | **−9 dBFS** | Al límite con multipath constructivo |
| 25 / 50 / 0.25 (nuevo) | −45 dBm | −86.7 dBm | −32 dBFS | −16 dBFS | 16 dB de margen a saturación y mejor figura de ruido |

A 2.44 GHz hay que sumar −8.5 dB de pérdida en todas las filas.

**Conclusión:** a 5 m la señal **del otro nodo no satura** el front-end con 30–40 / 30–40 dB. Los riesgos reales son otros:
- **Recorte digital en TX** con `txscale 0.3`.
- **SNR baja** con `rxgain 30`.
- **Fuga del TX propio** en FDD: con unos 20 dB de aislamiento entre antenas, la propia TX llega a −58 a −65 dBm, es decir, **20–30 dB por encima** de la señal deseada. Lo mitiga separar TX/RX 10 MHz y alejar físicamente las antenas TX y RX de cada nodo.

**Calibración** (el módem imprime cada 5 s):
1. Lanzar ambos nodos con los valores por defecto.
2. Subir `--rxgain` hasta que `EVM < −15 dB` y `RX pico < 0.5`.
3. Si `pico > 0.7`, bajar `--txgain` del otro nodo.
4. Con `EVM < −20 dB` estable se puede pasar a `--mod qam16` (unas 2× de capacidad; el receptor la detecta solo).

### 2.2 CFO, SFO, prefijo cíclico

- **Subportadoras:** Δf = 2 MHz / 64 = **31.25 kHz**. El layout por defecto de liquid para M=64 tiene 44 datos + 6 pilotos + 14 nulas (incluida DC). La ocupación es de ±781 kHz, dentro de los 2 MHz de filtro analógico.
- **CFO** sin referencia de 10 MHz, suponiendo ±2 ppm relativos entre los VCTCXO: **±1.83 kHz @ 915 MHz** (ε = 0.06 Δf) y **±4.88 kHz @ 2.44 GHz** (ε = 0.16 Δf). `ofdmflexframesync` estima el CFO grueso con los símbolos S0 (periodo M/2, rango |ε| < 1 Δf) y sigue la fase con los pilotos. Hay margen de sobra. El valor medido se imprime ahora como `CFO=… Hz`.
- **SFO:** 2 ppm × 14 720 muestras = 0.03 muestras de deriva por trama. Despreciable.
- **CP:** 16 muestras = **8 µs**. En interior a 5 m la dispersión de retardo es < 100 ns, así que sobra.
- **DC offset e IQ:** la subportadora DC es nula y el AD9361 tiene seguimiento de DC y cuadratura activado por defecto. No afecta.

### 2.3 Tasa útil OFDM frente a video

Parámetros: QPSK, Hamming(12,8), símbolo de 80 muestras (40 µs). Tasa bruta codificada = 44·2 / 40 µs = **2.2 Mbps**. Tras FEC: **1.467 Mbps**.

| Paquete IP | Símbolos (S0a, S0b, S1 + cab + payload + cola) | Muestras | Tras padding | Aire |
|---|---|---|---|---|
| 1260 B (datagrama QUIC lleno) | 3 + 7 + 173 + 1 = 184 | 14 720 | 15 360 → 16 384 | **8.19 ms** |
| 60 B (ACK) con buffer de 8192 | 3 + 7 + 9 + 1 = 20 | 1 600 | 2 048 → 8 192 | 4.10 ms |
| 60 B (ACK) con buffer de 2048 (nuevo) | 20 | 1 600 | 2 048 | **1.02 ms** |

La cabecera de liquid ocupa 7 símbolos: (6 + 8 B usuario + CRC32) = 18 B → Golay 1/2 = 36 B → 288 símbolos BPSK / 44 = 6.5 → 7.

- **Capacidad máxima** (aire al 100 %, sin pérdidas): 122 paquetes/s → **1.23 Mbps IP**, **1.15 Mbps de video**.
- **Video a 800 kbps** (diseño anterior): 85 paquetes/s → **70 % de ocupación**. Las IDR desbordan la cola.
- **Video a 600 kbps** (nuevo): 64 paquetes/s → **52 %**. Margen para IDR, pérdidas y retransmisión del handshake.

### 2.4 Bytes por paquete hasta el MTU

| Capa | Bytes | Acumulado |
|---|---|---|
| Payload NALU (`SIZE_MAX_PACKET`) | 1176 | 1176 |
| VideoHeader | 24 | **1200** (= `QUIC_DATAGRAM_SAFE_PAYLOAD`) |
| Frame DATAGRAM (tipo 0x31 + varint de longitud) | 1 + 2 | 1203 |
| Cabecera corta QUIC (flags + DCID 8 + PN 1–4) | 10–13 | 1216 |
| Tag AEAD | 16 | **1232** (payload UDP ≤ 1252 inicial de picoquic ✓) |
| UDP + IPv4 | 8 + 20 | **1260** ≤ MTU 1400 de rf0 ✓ |

Hay 140 B de margen para un ACK coalescido. **No hay fragmentación IP**: DF está activo y `max_packet_size = 1372` impide probes mayores que el TUN. Para la trama liquid el paquete IP de 1260 B es el payload, sin límite práctico; el módem además rechaza payloads mayores que la MTU.

### 2.5 Temporizadores QUIC sobre RF

RTT estimado: 8.2 ms de dato + 1 ms de ACK + 4–8 ms de buffers USB RX + latencia de TUN/proceso. Con cola, hasta 16 × 8.2 ≈ 130 ms. Con un RTT de **20–150 ms**:
- Los valores por defecto de picoquic son compatibles: RTT inicial de 250 ms, PTO ≈ 3·RTT y timeout de inactividad/handshake de 30 s.
- El handshake (Initial de 1252 B y ~3–4 paquetes del servidor con el certificado) tarda ~50–100 ms en aire.
- No se esperan desconexiones prematuras. Lo que sí castigaba era NewReno ante pérdidas no congestivas (hallazgo #5).

---

## 3. Uso tras el parche

```
# Nodo A (emisor, OrbStack arm64)
sudo ./rf_modem --tun rf0 --cidr 10.10.1.1/30 --txfreq 910e6 --rxfreq 920e6
# Nodo B (receptor, WSL2)
sudo ./rf_modem --tun rf0 --cidr 10.10.1.2/30 --txfreq 920e6 --rxfreq 910e6
```

Opciones nuevas: `--half-duplex`, `--mod`, `--fec`, `--node-id`.

**Cambia el CLI:** `--freq X` sin `--half-duplex` ahora termina con error explicativo.

## 4. Riesgos de despliegue no verificables desde el código

- **USB en VMs.** Confirma `bladeRF-cli -p` dentro de OrbStack: OrbStack históricamente no ofrecía passthrough USB. En WSL2 hace falta `usbipd`. Si `overruns bladeRF` sube en el receptor WSL2, el cuello es USB/IP: baja `--samplerate` a 1.5e6.
- **Firmas de picoquic.** Usé `tp.max_packet_size` y `picoquic_set_default_congestion_algorithm_by_name()`. Si tu checkout es antiguo, el comentario en el código indica la alternativa: `picoquic_bbr.h` + `picoquic_set_default_congestion_algorithm`.
- **Modelo de potencia.** Los niveles absolutos de §2.1 son estimaciones de ±10 dB. Las cifras que mandan son EVM y el pico RX impresos por el módem.

## 5. Qué no se pudo verificar

- **Sin compilación real:** no se compiló contra libbladeRF, picoquic ni liquid-dsp. Solo hubo análisis sintáctico con stubs; liquid.h sí era el real.
- **Sin prueba en hardware.**
