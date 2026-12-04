#include "ffmpeg_video_source.h"
#include "config.h"
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <cerrno>
#include <cstdlib>
#include <csignal>
#include <sys/wait.h>
#include <stdexcept>
#include <iostream>
#include <string>
#include <vector>

namespace {
    // Fuente de video por defecto; se puede sobreescribir sin recompilar:
    //   VIDEO_INPUT_URL       URL/archivo de entrada (default: cámara IP MJPEG)
    //   VIDEO_INPUT_FORMAT    formato de entrada de ffmpeg (default mjpeg). Con
    //                         "lavfi" y VIDEO_INPUT_URL=testsrc=size=640x480:rate=15
    //                         se obtiene una fuente sintética reproducible.
    //   VIDEO_INPUT_DURATION  segundos a capturar (ffmpeg -t); vacío = sin límite
    // Archivos y lavfi se leen con -re (a velocidad real); ver más abajo.
    //   VIDEO_SLICE_MAX_SIZE  bytes máx. por slice (x264 slice-max-size). Con ~1100
    //                         cada NALU cabe en UN datagrama: perder un datagrama
    //                         cuesta un slice, no el cuadro entero (un IDR de 20+
    //                         fragmentos llega completo con prob. (1-p)^20).
    //   VIDEO_INTRA_REFRESH=1 refresco intra progresivo en vez de IDR periódicos:
    //                         sin picos de tamaño cada GOP.
    const char* FFMPEG_INPUT_URL = "http://10.126.230.179:8080/video";
}

FfmpegVideoSource::FfmpegVideoSource() : pid_(-1), stdout_fd_(-1) {
    // Los argumentos se construyen ANTES del fork: el proceso ya tiene hilos (red
    // QUIC) y entre fork() y exec() no es seguro usar malloc/std::string (puede
    // haber un lock de malloc tomado por otro hilo => bloqueo).
    const char* env_url = std::getenv("VIDEO_INPUT_URL");
    const std::string url = (env_url && *env_url) ? env_url : FFMPEG_INPUT_URL;
    const char* env_fmt = std::getenv("VIDEO_INPUT_FORMAT");
    const std::string in_fmt = (env_fmt && *env_fmt) ? env_fmt : "mjpeg";
    const char* env_dur = std::getenv("VIDEO_INPUT_DURATION");
    const std::string duration = (env_dur && *env_dur) ? env_dur : "";
    const char* env_slice = std::getenv("VIDEO_SLICE_MAX_SIZE");
    const char* env_ir = std::getenv("VIDEO_INTRA_REFRESH");
    std::string x264_params = "repeat-headers=1";            // SPS/PPS delante de cada IDR
    if (env_slice && *env_slice) x264_params += ":slice-max-size=" + std::to_string(std::atoi(env_slice));
    if (env_ir && *env_ir && std::string(env_ir) != "0") x264_params += ":intra-refresh=1";
    const std::string kbps = std::to_string(config::VIDEO_BITRATE_KBPS) + "k";
    const std::string bufsize = std::to_string(config::VIDEO_VBV_KBITS) + "k";
    const std::string gop = std::to_string(config::VIDEO_GOP_FRAMES);
    const std::string vf = "scale=" + std::to_string(config::VIDEO_WIDTH) + ":-2,fps=" +
                           std::to_string(config::VIDEO_FPS);

    std::vector<std::string> args = {
        "ffmpeg", "-hide_banner",
        "-nostdin",                         // si no, ffmpeg lee el teclado (1/2/3/q) del emisor
        "-loglevel", "error", "-nostats",
    };
    // Fuente en vivo (cámara IP MJPEG, v4l2, URL de red): sin búfer de entrada.
    // Archivo o lavfi: -re (a velocidad real) y SIN nobuffer: con -re sobre un
    // archivo, nobuffer hace que ffmpeg pierda más de la mitad de los cuadros
    // (100 de 225 en una prueba de 15 s).
    const bool live = in_fmt == "mjpeg" || in_fmt == "v4l2" ||
                      url.find("://") != std::string::npos;
    if (live) {
        args.insert(args.end(), {"-fflags", "nobuffer", "-flags", "low_delay"});
    } else {
        args.push_back("-re");
    }
    args.insert(args.end(), {"-f", in_fmt, "-i", url});
    if (!duration.empty()) args.insert(args.end(), {"-t", duration});
    args.insert(args.end(), {
        "-vf", vf,
        "-pix_fmt", "yuv420p",
        "-c:v", "libx264", "-preset", "ultrafast", "-tune", "zerolatency",
        "-b:v", kbps, "-maxrate", kbps, "-bufsize", bufsize,   // el enlace RF aguanta ~1.3 Mbps
        "-g", gop, "-keyint_min", gop,      // IDR frecuente: recuperación rápida tras pérdidas
        "-x264-params", x264_params,
        "-f", "h264", "pipe:1"
    });
    std::vector<char*> argv;
    for (auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) != 0) {
        throw std::runtime_error("No se pudo crear el pipe para ffmpeg");
    }

    pid_ = fork();
    if (pid_ < 0) {
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        throw std::runtime_error("No se pudo hacer fork para lanzar ffmpeg");
    }

    if (pid_ == 0) {
        // ==== Proceso hijo (solo llamadas async-signal-safe) ====
        dup2(pipefd[1], STDOUT_FILENO);  // dup2 deja la copia SIN CLOEXEC; los originales se cierran en exec

        // stderr se hereda: con -loglevel error solo aparecen errores reales
        // (entrada inexistente, formato equivocado...). Antes iba a /dev/null y
        // un fallo de la fuente parecía un EOF sin explicación.

        execvp("ffmpeg", argv.data());
        _exit(127);
    }

    // ==== Proceso padre ====
    ::close(pipefd[1]);
    stdout_fd_ = pipefd[0];
}

FfmpegVideoSource::~FfmpegVideoSource() {
    close();
}

ByteBuffer FfmpegVideoSource::read_chunk() {
    if (stdout_fd_ < 0) {
        eof_ = true;
        return ByteBuffer();
    }

    // Espera acotada: así el bucle principal puede ver g_stop aunque ffmpeg no
    // entregue datos (fuente caída, red lenta).
    pollfd pfd{};
    pfd.fd = stdout_fd_;
    pfd.events = POLLIN;
    int pr = poll(&pfd, 1, 200);
    if (pr == 0) return ByteBuffer();                      // timeout, no es EOF
    if (pr < 0) {
        if (errno == EINTR) return ByteBuffer();
        eof_ = true;
        return ByteBuffer();
    }

    ByteBuffer chunk(config::LECTURE_SIZE);
    ssize_t n = ::read(stdout_fd_, chunk.data(), chunk.size());
    if (n < 0 && (errno == EINTR || errno == EAGAIN)) return ByteBuffer();
    if (n <= 0) {
        std::cout << "ffmpeg cerró su salida (EOF)." << std::endl;
        eof_ = true;
        return ByteBuffer();
    }
    chunk.resize(static_cast<size_t>(n));
    return chunk;
}

std::vector<ByteBuffer> FfmpegVideoSource::obtain_nalus_from_chunk(const ByteBuffer& chunk) {
    if (chunk.empty()) {
        return {};
    }

    stream_buffer_.insert(stream_buffer_.end(), chunk.begin(), chunk.end());

    auto result = extract_nalus_chunk(stream_buffer_);
    std::vector<ByteBuffer>& nalus = result.first;
    size_t remain_buffer = result.second;

    if (remain_buffer > stream_buffer_.size()) {
        remain_buffer = stream_buffer_.size();
    }

    ByteBuffer tail(stream_buffer_.end() - static_cast<long>(remain_buffer), stream_buffer_.end());
    stream_buffer_ = std::move(tail);

    return nalus;
}

void FfmpegVideoSource::close() {
    if (stdout_fd_ >= 0) {
        ::close(stdout_fd_);
        stdout_fd_ = -1;
    }
    if (pid_ > 0) {
        kill(pid_, SIGTERM);
        // Hasta 2 s para que ffmpeg termine; luego SIGKILL (sin zombis ni bloqueo infinito).
        int status = 0;
        pid_t r = 0;
        for (int i = 0; i < 40; ++i) {
            r = waitpid(pid_, &status, WNOHANG);
            if (r != 0) break;
            usleep(50000);
        }
        if (r == 0) {
            kill(pid_, SIGKILL);
            waitpid(pid_, &status, 0);
        }
        pid_ = -1;
    }
}
