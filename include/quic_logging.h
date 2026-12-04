#pragma once
// Registro de picoquic activable por variables de entorno, sin recompilar:
//   QUIC_TEXTLOG=/ruta/archivo.log   log de texto detallado (handshake, pérdidas)
//   QUIC_QLOG_DIR=/ruta/dir          un .qlog por conexión (qvis.quictools.info)
#include <cstdlib>
#include <iostream>

extern "C" {
#include <picoquic.h>
#include <picoquic_logger.h>
#include <autoqlog.h>
}

inline void apply_quic_logging(picoquic_quic_t* quic, const char* who) {
    if (const char* f = std::getenv("QUIC_TEXTLOG"); f && *f) {
        if (picoquic_set_textlog(quic, f) == 0) {
            picoquic_set_log_level(quic, 1);
            std::cout << "[" << who << "] log de texto de picoquic en " << f << std::endl;
        } else {
            std::cerr << "[" << who << "] no se pudo abrir QUIC_TEXTLOG=" << f << std::endl;
        }
    }
    if (const char* d = std::getenv("QUIC_QLOG_DIR"); d && *d) {
        if (picoquic_set_qlog(quic, d) == 0) {
            std::cout << "[" << who << "] qlog en " << d << std::endl;
        } else {
            std::cerr << "[" << who << "] no se pudo activar QUIC_QLOG_DIR=" << d << std::endl;
        }
    }
}
