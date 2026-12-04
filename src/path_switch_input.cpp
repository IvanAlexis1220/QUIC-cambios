#include "path_switch_input.h"
#include <termios.h>
#include <unistd.h>
#include <cstdio>
#include <sys/select.h>

namespace {
    termios g_original_termios{};
}

PathSwitchInput::PathSwitchInput(std::function<void(char)> on_key)
    : on_key_(std::move(on_key)) {

    // Pone la terminal en modo "raw-ish": sin buffer de línea (ICANON) y sin
    // eco, para poder leer teclas sueltas ('1'/'2'/'3') sin esperar Enter.
    if (isatty(STDIN_FILENO)) {
        termios raw{};
        if (tcgetattr(STDIN_FILENO, &g_original_termios) == 0) {
            saved_termios_valid_ = 1;
            raw = g_original_termios;
            raw.c_lflag &= ~(ICANON | ECHO);
            raw.c_cc[VMIN] = 0;
            raw.c_cc[VTIME] = 0;
            tcsetattr(STDIN_FILENO, TCSANOW, &raw);
        }
        std::printf(
            "\n[PathSwitchInput] Controles: '1' = forzar WiFi, '2' = forzar USB-C, "
            "'3' = multipath real (ambos), 'q' = salir del programa.\n\n");
    }

    thread_ = std::thread(&PathSwitchInput::thread_main, this);
}

PathSwitchInput::~PathSwitchInput() {
    stop_.store(true);
    if (thread_.joinable()) {
        thread_.join();
    }
    if (saved_termios_valid_) {
        tcsetattr(STDIN_FILENO, TCSANOW, &g_original_termios);
    }
}

void PathSwitchInput::thread_main() {
    while (!stop_.load()) {
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(STDIN_FILENO, &read_fds);

        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 200000; // 200ms: suficiente para no acaparar CPU y responder rápido

        int ready = select(STDIN_FILENO + 1, &read_fds, nullptr, nullptr, &tv);
        if (ready > 0 && FD_ISSET(STDIN_FILENO, &read_fds)) {
            char c = 0;
            ssize_t n = read(STDIN_FILENO, &c, 1);
            if (n == 1 && on_key_) {
                on_key_(c);
            } else if (n == 0) {
                return;   // stdin cerrado (p. ej. </dev/null en pruebas): sin teclado
            }
        }
    }
}
