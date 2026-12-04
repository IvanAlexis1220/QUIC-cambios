#pragma once
#include <cstdint>
#include <cstddef>

// Configuración de la capa QUIC multipath, sobre enlaces de radio (bladeRF).
//
// ARQUITECTURA:
// picoquic (QuicMultipathTransport) ve "interfaces de red locales". Esas
// interfaces (rf0 / rf1) son TUN virtuales que expone el programa rf_modem,
// que es quien transmite/recibe de verdad por la bladeRF.
//
// ESTADO ACTUAL DEL HARDWARE:
// Hay UNA bladeRF por nodo => UN solo enlace RF (rf0). El multipath queda
// planteado pero DESACTIVADO (ENABLE_MULTIPATH = false). Con el flag en false:
//   - no se abre el socket secundario, no se hace probe de segundo path,
//   - las teclas 2/3 solo imprimen un aviso y se queda en PRIMARY.
// Cuando haya una segunda bladeRF por nodo (rf1 levantado por una segunda
// instancia de rf_modem con --device y --channel propios), basta con poner
// ENABLE_MULTIPATH = true en AMBOS lados (emisor y receptor), recompilar y
// usar las teclas 1/2/3 para cambiar de path de forma manual. Más adelante
// el cambio automático solo tiene que llamar a set_active_path().

namespace quic_config {

    // --- Identidad del protocolo ---
    constexpr char ALPN[] = "video-multipath-1";

    // --- Direccionamiento del servidor QUIC (el receptor) ---
    constexpr char QUIC_SERVER_IP[] = "10.10.1.2";
    constexpr uint16_t QUIC_SERVER_PORT = 4433;

    // --- Multipath ---
    // OJO: debe tener el MISMO valor en emisor y receptor (es un parámetro de
    // transporte que se negocia en el handshake).
    constexpr bool ENABLE_MULTIPATH = false;

    // Interfaces virtuales creadas por rf_modem en el EMISOR.
    constexpr char PRIMARY_LOCAL_IP[]   = "10.10.1.1";  // lado emisor del enlace rf0
    constexpr char PRIMARY_DEVICE[]     = "rf0";
    constexpr char SECONDARY_LOCAL_IP[] = "10.10.2.1";  // lado emisor del enlace rf1 (futuro)
    constexpr char SECONDARY_DEVICE[]   = "rf1";

    constexpr uint16_t PRIMARY_LOCAL_PORT   = 0; // 0 = que el kernel asigne uno
    constexpr uint16_t SECONDARY_LOCAL_PORT = 0;

    // --- Parámetros de radiofrecuencia (SOLO INFORMATIVO) ---
    // Este programa no controla la bladeRF; lo hace rf_modem. Estas constantes
    // son la única referencia de qué frecuencia usa cada enlace.
    //
    // Cada enlace es FDD: una frecuencia por SENTIDO. La bladeRF tiene LO de TX
    // y LO de RX independientes, así que un solo equipo puede transmitir en una
    // frecuencia y recibir en otra a la vez. Así los ACKs de QUIC (sentido
    // B->A) no chocan con los datos de video (sentido A->B).
    //
    // IMPORTANTE (limitación del AD9361): TX1/TX2 comparten LO y RX1/RX2
    // comparten otro. Un segundo enlace a OTRA frecuencia requiere una SEGUNDA
    // bladeRF por nodo (otro --device en rf_modem).
    //
    //   Nodo A (emisor):    rf_modem --txfreq <A_TO_B> --rxfreq <B_TO_A>
    //   Nodo B (receptor):  rf_modem --txfreq <B_TO_A> --rxfreq <A_TO_B>
    //
    // Ajusta a la banda ISM permitida en tu entorno.
    // 10 MHz de separación (antes 5): a 5 m la fuga del TX propio hacia el RX
    // propio (antenas a centímetros) es 20-30 dB más fuerte que la señal del
    // otro nodo; más separación = más rechazo del filtro analógico del AD9361.
    constexpr double PRIMARY_RF_FREQ_A_TO_B_HZ   = 910000000.0;   // video (emisor -> receptor)
    constexpr double PRIMARY_RF_FREQ_B_TO_A_HZ   = 920000000.0;   // ACKs (receptor -> emisor)
    constexpr double SECONDARY_RF_FREQ_A_TO_B_HZ = 2440000000.0;  // futuro, 2da bladeRF
    constexpr double SECONDARY_RF_FREQ_B_TO_A_HZ = 2450000000.0;  // futuro, 2da bladeRF
    constexpr double RF_SAMPLE_RATE_HZ = 2000000.0;
    constexpr double RF_TX_GAIN_DB     = 25.0;   // punto de partida a 5 m; calibrar con EVM
    constexpr double RF_RX_GAIN_DB     = 50.0;

    // --- TLS ---
    constexpr char SERVER_CERT_FILE[] = "certs/cert.pem";
    constexpr char SERVER_KEY_FILE[]  = "certs/key.pem";
    constexpr bool CLIENT_SKIP_CERT_VERIFY = true;

    // --- Datagramas QUIC (RFC 9221) y MTU ---
    // Datagrama de aplicación (VideoHeader 24 B + payload) <= 1200 B.
    // Sobre eso picoquic añade ~30-35 B (cabecera corta + tag AEAD + frame
    // DATAGRAM) y UDP/IP otros 28 B  =>  ~1260-1270 B en el cable.
    // Por eso la MTU del TUN (rf_modem --mtu) debe ser MAYOR que ~1270.
    // Con 1200 (valor anterior) los paquetes no cabían.
    constexpr size_t QUIC_DATAGRAM_SAFE_PAYLOAD = 1200;
    constexpr size_t RF_TUN_MTU = 1400;           // úsalo en rf_modem --mtu
    constexpr size_t QUIC_WIRE_OVERHEAD_ESTIMATE = 64; // QUIC + UDP + IP, con margen
    // Tamaño máximo de payload UDP que anunciamos (tp max_udp_payload_size).
    // Sin esto picoquic hace PMTUD hasta 1440 B: con DF activo esos probes
    // (1468 B en IP) no caben en la MTU 1400 del TUN y fallan con EMSGSIZE.
    constexpr uint32_t QUIC_MAX_UDP_PAYLOAD = static_cast<uint32_t>(RF_TUN_MTU - 20 - 8);
    // Control de congestión: BBR. Con NewReno (default de picoquic) cada CRC
    // fallido del módem (pérdida NO congestiva) reduce cwnd a la mitad y la
    // cola de datagramas se llena; BBR modela ancho de banda y RTT.
    constexpr bool QUIC_USE_BBR = true;

    // --- Cola de salida (emisor) ---
    // Cola ÚNICA con 4 niveles de prioridad (el path lo decide picoquic según
    // el estado available/backup de cada path, no una cola por path).
    //
    // Tamaño: debe alojar una IDR completa + algunos P. Con el bitrate de
    // video limitado (~800 kbps) una IDR ronda 30-60 paquetes.
    constexpr size_t MAX_PENDING_DATAGRAMS = 96;

    // Caducidad en cola (ms) para NALUs no críticas: pasado ese tiempo ya no
    // sirve enviarlas (video en tiempo real). 0 = sin caducidad.
    // CRITICAL (SPS/PPS) y HIGH (IDR) NO caducan por edad, solo por capacidad.
    // Debe superar el tiempo de aire de una IDR completa (~22 datagramas x 8.2 ms
    // = ~180 ms con VIDEO_VBV_KBITS=200) más el RTT; si no, los P que vienen
    // justo detrás de cada IDR caducan y el GOP entero se corrompe.
    constexpr uint32_t MAX_AGE_NORMAL_MS = 400;
    constexpr uint32_t MAX_AGE_LOW_MS    = 100;

    // Orden de salida:
    //   false (recomendado): CRITICAL primero; el resto en orden de CAPTURA
    //     (nalu_id ascendente). La prioridad decide qué se DESCARTA bajo
    //     congestión, no el orden, para no provocar inversiones (p. ej. el SEI
    //     LOW saliendo después de la IDR haría esperar al reorder buffer).
    //   true: prioridad estricta CRITICAL > HIGH > NORMAL > LOW (comportamiento
    //     anterior). Genera inversiones de orden en el receptor.
    constexpr bool STRICT_PRIORITY_DEQUEUE = false;

    // --- Receptor: reordenamiento y entrega ---
    constexpr uint32_t REORDER_WINDOW_MS         = 60;   // espera por un hueco
    constexpr uint32_t REORDER_INFLIGHT_GRACE_MS = 120;  // no saltar una NALU si llegó un fragmento hace menos de esto
    constexpr uint32_t REORDER_MAX_HOLD_MS       = 500;  // tope absoluto de espera por una NALU en vuelo
    constexpr uint32_t PENDING_NALU_TTL_MS       = 1000; // NALU incompleta sin fragmentos nuevos => se abandona
    constexpr size_t   FFPLAY_QUEUE_MAX_NALUS    = 128;  // cola hacia ffplay antes de descartar P/SEI
    constexpr int      RX_IDLE_TIMEOUT_MS        = 15000; // fin de transmisión (solo tras el 1er datagrama); 5 s cortaba el experimento ante un desvanecimiento corto
    constexpr size_t   RX_DATAGRAM_QUEUE_MAX     = 2048;  // cola hilo de red -> hilo principal del receptor

} // namespace quic_config
