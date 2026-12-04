#pragma once
#include <functional>
#include <thread>
#include <atomic>

// Utilidad heredada del plan de la Fase 1 ("teclas 1/2 para cambiar de
// path"), adaptada para pilotar QuicMultipathTransport::set_active_path()
// en tiempo real mientras corre capture_quic.
//
// Uso:
//   PathSwitchInput input([&](char key) {
//       if (key == '1') transport.set_active_path(QuicMultipathTransport::ActivePath::PRIMARY);
//       else if (key == '2') transport.set_active_path(QuicMultipathTransport::ActivePath::SECONDARY);
//       else if (key == '3') transport.set_active_path(QuicMultipathTransport::ActivePath::BOTH);
//   });
//   ... (bucle principal) ...
//   // el destructor restaura el modo de terminal automáticamente

class PathSwitchInput {
public:
    explicit PathSwitchInput(std::function<void(char)> on_key);
    ~PathSwitchInput();

    PathSwitchInput(const PathSwitchInput&) = delete;
    PathSwitchInput& operator=(const PathSwitchInput&) = delete;

private:
    void thread_main();

    std::function<void(char)> on_key_;
    std::atomic<bool> stop_{false};
    std::thread thread_;
    int saved_termios_valid_ = 0;
};
