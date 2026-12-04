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
    // Fuente de video por defecto; se puede sobreescribir sin recompilar con
    // la variable de entorno VIDEO_INPUT_URL.
    const char* FFMPEG_INPUT_URL = "http://10.126.230.179:8080/video";
}

FfmpegVideoSource::FfmpegVideoSource() : pid_(-1), stdout_fd_(-1) {
    // Los argumentos se construyen ANTES del fork: el proceso ya tiene hilos (red
    // QUIC) y entre fork() y exec() no es seguro usar malloc/std::string (puede
    // haber un lock de malloc tomado por otro hilo => bloqueo).
    const char* env_url = std::getenv("VIDEO_INPUT_URL");
    const std::string url = (env_url && *env_url) ? env_url : FFMPEG_INPUT_URL;
    const std::string kbps = std::to_string(config::VIDEO_BITRATE_KBPS) + "k";
    const std::string bufsize = std::to_string(config::VIDEO_VBV_KBITS) + "k";
    const std::string gop = std::to_string(config::VIDEO_GOP_FRAMES);
    const std::string vf = "scale=" + std::to_string(config::VIDEO_WIDTH) + ":-2,fps=" +
                           std::to_string(config::VIDEO_FPS);

    std::vector<std::string> args = {
        "ffmpeg", "-hide_banner",
        "-nostdin",                         // si no, ffmpeg lee el teclado (1/2/3/q) del emisor
        "-fflags", "nobuffer", "-flags", "low_delay",
        "-f", "mjpeg", "-i", url,
        "-vf", vf,
        "-pix_fmt", "yuv420p",
        "-c:v", "libx264", "-preset", "ultrafast", "-tune", "zerolatency",
        "-b:v", kbps, "-maxrate", kbps, "-bufsize", bufsize,   // el enlace RF aguanta ~1.3 Mbps
        "-g", gop, "-keyint_min", gop,      // IDR frecuente: recuperación rápida tras pérdidas
        "-x264-params", "repeat-headers=1", // SPS/PPS delante de cada IDR
        "-f", "h264", "pipe:1"
    };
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

        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            ::close(devnull);
        }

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
