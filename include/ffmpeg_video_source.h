#pragma once
#include <vector>
#include <cstdint>
#include <sys/types.h>
#include "nalu_parser.h"

// Traducción de ffmpeg_video_source.py
// Lanza ffmpeg como subproceso (fork/exec) y lee su stdout en crudo (h264 raw).

class FfmpegVideoSource {
public:
    FfmpegVideoSource();
    ~FfmpegVideoSource();

    FfmpegVideoSource(const FfmpegVideoSource&) = delete;
    FfmpegVideoSource& operator=(const FfmpegVideoSource&) = delete;

    // Lee un chunk crudo de bytes desde el stdout de ffmpeg.
    // Un ByteBuffer vacío indica EOF o error de lectura.
    ByteBuffer read_chunk();

    // Acumula el chunk en el buffer interno y extrae las NALUs completas.
    std::vector<ByteBuffer> obtain_nalus_from_chunk(const ByteBuffer& chunk);

    void close();

    // true cuando ffmpeg cerró su salida (terminó o murió). El bucle del
    // emisor debe salir: si no, read_chunk() devuelve vacío en un bucle activo.
    bool eof() const { return eof_; }

private:
    pid_t pid_;
    int stdout_fd_;
    ByteBuffer stream_buffer_;
    bool eof_ = false;
};
