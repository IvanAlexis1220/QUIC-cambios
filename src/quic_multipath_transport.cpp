#include "quic_multipath_transport.h"
#include "quic_config.h"
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <iostream>
#include <algorithm>

// ============================================================================
// NOTA DE COMPATIBILIDAD: las firmas de picoquic usadas son las mismas de la
// versión anterior. Si tu checkout difiere, el compilador lo señalará.
// ============================================================================

namespace {
    using Clock = std::chrono::steady_clock;

    bool ip_to_sockaddr(const std::string& ip, uint16_t port, sockaddr_storage& out) {
        std::memset(&out, 0, sizeof(out));
        sockaddr_in* sin = reinterpret_cast<sockaddr_in*>(&out);
        sin->sin_family = AF_INET;
        sin->sin_port = htons(port);
        return inet_pton(AF_INET, ip.c_str(), &sin->sin_addr) == 1;
    }

    int resolve_if_index(const std::string& device_name) {
        if (device_name.empty()) return 0;
        return static_cast<int>(if_nametoindex(device_name.c_str()));
    }

    // 0 = CRITICAL, 1 = HIGH, 2 = NORMAL, 3 = LOW
    size_t level_of(Priority p) {
        switch (p) {
            case Priority::CRITICAL: return 0;
            case Priority::HIGH:     return 1;
            case Priority::NORMAL:   return 2;
            case Priority::LOW:      return 3;
        }
        return 2;
    }

    const char* level_name(size_t level) {
        static const char* names[4] = {"CRITICAL", "HIGH", "NORMAL", "LOW"};
        return level < 4 ? names[level] : "?";
    }

    int64_t age_ms(Clock::time_point since, Clock::time_point now) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(now - since).count();
    }
}

// ---------------------------------------------------------------------------
// PriorityQueues
// ---------------------------------------------------------------------------

bool QuicMultipathTransport::PriorityQueues::empty() const {
    for (const auto& d : q) if (!d.empty()) return false;
    return true;
}

size_t QuicMultipathTransport::PriorityQueues::total_size() const {
    size_t n = 0;
    for (const auto& d : q) n += d.size();
    return n;
}

void QuicMultipathTransport::PriorityQueues::push(QueuedDatagram&& d) {
    q[level_of(d.priority)].push_back(std::move(d));
}

int QuicMultipathTransport::PriorityQueues::next_level() const {
    // SPS/PPS (CRITICAL) siempre primero: son diminutos y sin ellos nada decodifica.
    if (!q[0].empty()) return 0;

    if (quic_config::STRICT_PRIORITY_DEQUEUE) {
        for (int i = 1; i < 4; ++i) if (!q[i].empty()) return i;
        return -1;
    }

    // Orden de captura: la cabeza con menor nalu_id entre HIGH/NORMAL/LOW.
    // Los fragmentos de una NALU están contiguos en su nivel, así que una NALU
    // en curso se termina antes de pasar a la siguiente.
    int best = -1;
    uint32_t best_id = 0;
    for (int i = 1; i < 4; ++i) {
        if (q[i].empty()) continue;
        uint32_t id = q[i].front().nalu_id;
        if (best < 0 || id < best_id) {
            best = i;
            best_id = id;
        }
    }
    return best;
}

QuicMultipathTransport::QueuedDatagram* QuicMultipathTransport::PriorityQueues::peek_next() {
    int l = next_level();
    return (l < 0) ? nullptr : &q[static_cast<size_t>(l)].front();
}

void QuicMultipathTransport::PriorityQueues::pop_next() {
    int l = next_level();
    if (l >= 0) q[static_cast<size_t>(l)].pop_front();
}

size_t QuicMultipathTransport::PriorityQueues::purge_nalu(size_t level, uint32_t nalu_id) {
    auto& dq = q[level];
    const size_t before = dq.size();
    dq.erase(std::remove_if(dq.begin(), dq.end(),
                            [nalu_id](const QueuedDatagram& d) { return d.nalu_id == nalu_id; }),
             dq.end());
    return before - dq.size();
}

bool QuicMultipathTransport::PriorityQueues::pick_victim(size_t& level, uint32_t& nalu_id) const {
    for (int i = 3; i >= 0; --i) {
        if (!q[static_cast<size_t>(i)].empty()) {
            level = static_cast<size_t>(i);
            nalu_id = q[static_cast<size_t>(i)].front().nalu_id;
            return true;
        }
    }
    return false;
}

void QuicMultipathTransport::PriorityQueues::collect_expired(Clock::time_point now,
                                                              std::vector<DropRecord>& out) {
    struct Limit { size_t level; uint32_t ms; };
    const Limit limits[2] = {
        {2, quic_config::MAX_AGE_NORMAL_MS},
        {3, quic_config::MAX_AGE_LOW_MS},
    };
    for (const auto& lim : limits) {
        if (lim.ms == 0) continue;
        auto& dq = q[lim.level];
        while (!dq.empty() && age_ms(dq.front().enqueued, now) > static_cast<int64_t>(lim.ms)) {
            uint32_t id = dq.front().nalu_id;
            size_t removed = purge_nalu(lim.level, id);
            out.push_back({lim.level, id, removed});
        }
    }
}

// ---------------------------------------------------------------------------
// Construcción / destrucción
// ---------------------------------------------------------------------------

QuicMultipathTransport::QuicMultipathTransport(const std::string& server_ip,
                                                uint16_t server_port,
                                                const PathEndpoint& primary_path,
                                                const PathEndpoint& secondary_path)
    : primary_ep_(primary_path), secondary_ep_(secondary_path) {

    for (auto& c : dropped_nalus_by_level_) c.store(0);

    secondary_enabled_ = quic_config::ENABLE_MULTIPATH && !secondary_ep_.local_ip.empty();
    active_path_.store(secondary_enabled_ ? ActivePath::BOTH : ActivePath::PRIMARY);

    if (!ip_to_sockaddr(server_ip, server_port, server_addr_)) {
        throw std::runtime_error("IP de servidor QUIC inválida: " + server_ip);
    }

    primary_if_index_ = resolve_if_index(primary_ep_.device_name);
    secondary_if_index_ = resolve_if_index(secondary_ep_.device_name);

    uint64_t current_time = picoquic_current_time();

    quic_ = picoquic_create(
        4, nullptr, nullptr, nullptr,
        quic_config::ALPN,
        nullptr, nullptr, nullptr, nullptr, nullptr,
        current_time,
        nullptr, nullptr, nullptr, 0);

    if (quic_ == nullptr) {
        throw std::runtime_error("No se pudo crear el contexto picoquic (cliente)");
    }

    auto cleanup = [this]() {
        if (primary_fd_ >= 0) { ::close(primary_fd_); primary_fd_ = -1; }
        if (secondary_fd_ >= 0) { ::close(secondary_fd_); secondary_fd_ = -1; }
        if (wake_fd_ >= 0) { ::close(wake_fd_); wake_fd_ = -1; }
        if (quic_ != nullptr) { picoquic_free(quic_); quic_ = nullptr; }
    };

    if (quic_config::CLIENT_SKIP_CERT_VERIFY) {
        picoquic_set_null_verifier(quic_);
    }

    if (quic_config::ENABLE_MULTIPATH) {
        picoquic_set_default_multipath_option(quic_, 1);
    }

    // Anunciar soporte de datagramas QUIC (RFC 9221) y acotar el tamaño de
    // paquete a lo que cabe en el TUN del módem (evita probes PMTUD inútiles).
    {
        picoquic_tp_t tp = *picoquic_get_default_tp(quic_);
        tp.max_datagram_frame_size = PICOQUIC_MAX_PACKET_SIZE;
        tp.max_packet_size = quic_config::QUIC_MAX_UDP_PAYLOAD;
        picoquic_set_default_tp(quic_, &tp);
    }
    if (quic_config::QUIC_USE_BBR) {
        // En checkouts antiguos de picoquic sin *_by_name: incluir
        // "picoquic_bbr.h" y usar picoquic_set_default_congestion_algorithm(quic_, picoquic_bbr_algorithm).
        picoquic_set_default_congestion_algorithm_by_name(quic_, "bbr");
    }

    if (!open_bound_socket(primary_ep_, primary_fd_, primary_port_)) {
        std::string ip = primary_ep_.local_ip;
        cleanup();
        throw std::runtime_error("No se pudo abrir/bind el socket primario (" + ip + " en " +
                                 primary_ep_.device_name + "). ¿Está corriendo rf_modem con --cidr " +
                                 ip + "/30?");
    }
    warn_if_mtu_too_small(primary_ep_);

    // El socket secundario solo existe si el multipath está habilitado.
    if (secondary_enabled_) {
        if (secondary_if_index_ == 0 && !secondary_ep_.device_name.empty()) {
            std::cerr << "[QuicMultipathTransport] Aviso: la interfaz " << secondary_ep_.device_name
                      << " no existe (¿falta la segunda instancia de rf_modem?)." << std::endl;
        }
        if (!open_bound_socket(secondary_ep_, secondary_fd_, secondary_port_)) {
            std::cerr << "[QuicMultipathTransport] Aviso: no se pudo abrir el socket "
                      << "secundario (" << secondary_ep_.local_ip << "). Se continúa "
                      << "sólo con el path primario." << std::endl;
            // Sin socket no hay segundo path: set_active_path(SECONDARY/BOTH)
            // debe rechazarse en vez de quedar "esperando confirmación" para siempre.
            secondary_enabled_ = false;
            active_path_.store(ActivePath::PRIMARY);
        } else {
            warn_if_mtu_too_small(secondary_ep_);
        }
    }

    wake_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake_fd_ < 0) {
        cleanup();
        throw std::runtime_error("No se pudo crear el eventfd de despertar");
    }

    cnx_ = picoquic_create_client_cnx(
        quic_,
        reinterpret_cast<struct sockaddr*>(&server_addr_),
        current_time,
        0,
        nullptr,
        quic_config::ALPN,
        &QuicMultipathTransport::picoquic_callback_trampoline,
        this);

    if (cnx_ == nullptr) {
        cleanup();
        throw std::runtime_error("No se pudo crear la conexión QUIC (cliente)");
    }
    cnx_alive_.store(true);

    // picoquic_create_client_cnx() ya inicia la conexión internamente.
    picoquic_enable_path_callbacks(cnx_, 1);

    net_thread_ = std::thread(&QuicMultipathTransport::network_thread_main, this);
}

QuicMultipathTransport::~QuicMultipathTransport() {
    close();
}

// ---------------------------------------------------------------------------
// Sockets
// ---------------------------------------------------------------------------

bool QuicMultipathTransport::open_bound_socket(const PathEndpoint& ep, int& out_fd, uint16_t& actual_port) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return false;

    if (!ep.device_name.empty()) {
        if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE,
                        ep.device_name.c_str(),
                        static_cast<socklen_t>(ep.device_name.size())) < 0) {
            std::cerr << "[QuicMultipathTransport] Aviso: SO_BINDTODEVICE("
                      << ep.device_name << ") falló (¿faltan privilegios? "
                      << "prueba con sudo/setcap). Continuando sólo con bind a IP."
                      << std::endl;
        }
    }

    // DF activado: un paquete mayor que la MTU del TUN falla de forma visible
    // (EMSGSIZE) y deja que picoquic ajuste su MTU, en vez de fragmentarse
    // silenciosamente en IP (muy costoso sobre un enlace RF).
    int pmtu = IP_PMTUDISC_DO;
    if (setsockopt(fd, IPPROTO_IP, IP_MTU_DISCOVER, &pmtu, sizeof(pmtu)) < 0) {
        std::cerr << "[QuicMultipathTransport] Aviso: no se pudo activar DF en "
                  << ep.device_name << "." << std::endl;
    }

    sockaddr_in local_addr{};
    local_addr.sin_family = AF_INET;
    local_addr.sin_port = htons(ep.local_port);
    if (inet_pton(AF_INET, ep.local_ip.c_str(), &local_addr.sin_addr) != 1) {
        ::close(fd);
        return false;
    }
    if (bind(fd, reinterpret_cast<sockaddr*>(&local_addr), sizeof(local_addr)) < 0) {
        ::close(fd);
        return false;
    }

    sockaddr_in bound_addr{};
    socklen_t bound_len = sizeof(bound_addr);
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&bound_addr), &bound_len) == 0) {
        actual_port = ntohs(bound_addr.sin_port);
    }

    out_fd = fd;
    return true;
}

void QuicMultipathTransport::warn_if_mtu_too_small(const PathEndpoint& ep) const {
    if (ep.device_name.empty()) return;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return;
    ifreq ifr{};
    std::strncpy(ifr.ifr_name, ep.device_name.c_str(), IFNAMSIZ - 1);
    if (ioctl(fd, SIOCGIFMTU, &ifr) == 0) {
        const size_t needed = quic_config::QUIC_DATAGRAM_SAFE_PAYLOAD + quic_config::QUIC_WIRE_OVERHEAD_ESTIMATE;
        if (static_cast<size_t>(ifr.ifr_mtu) < needed) {
            std::cerr << "[QuicMultipathTransport] AVISO: la MTU de " << ep.device_name
                      << " es " << ifr.ifr_mtu << " y se necesitan al menos " << needed
                      << " para datagramas de " << quic_config::QUIC_DATAGRAM_SAFE_PAYLOAD
                      << " B. Levanta rf_modem con --mtu " << quic_config::RF_TUN_MTU << "."
                      << std::endl;
        }
    }
    ::close(fd);
}

int QuicMultipathTransport::select_send_fd(int if_index, const sockaddr_storage& addr_from) const {
    if (secondary_fd_ >= 0) {
        if (if_index != 0 && if_index == secondary_if_index_ && secondary_if_index_ != primary_if_index_) {
            return secondary_fd_;
        }
        if (addr_from.ss_family == AF_INET) {
            const sockaddr_in* sin = reinterpret_cast<const sockaddr_in*>(&addr_from);
            char ip_str[INET_ADDRSTRLEN] = {0};
            inet_ntop(AF_INET, &sin->sin_addr, ip_str, sizeof(ip_str));
            if (secondary_ep_.local_ip == ip_str) return secondary_fd_;
        }
    }
    return primary_fd_;
}

void QuicMultipathTransport::wake_net_thread() {
    if (wake_fd_ >= 0) {
        uint64_t one = 1;
        ssize_t r = write(wake_fd_, &one, sizeof(one));
        (void)r;
    }
}

void QuicMultipathTransport::set_ready() {
    is_ready_.store(true);
    std::lock_guard<std::mutex> lock(ready_mutex_);
    ready_cv_.notify_all();
}

// ---------------------------------------------------------------------------
// Serialización del datagrama (header VideoHeader + payload, igual a UDP)
// ---------------------------------------------------------------------------

void QuicMultipathTransport::picoquic_datagram_wire(const NALUPacket& packet, ByteBuffer& out) {
    VideoHeader header;
    header.packet_sequence = packet.packet_sequence;
    header.nalu_id = packet.nalu_id;
    header.fragment_index = packet.fragment_index;
    header.fragment_count = packet.fragment_count;
    header.nal_type = packet.nal_type;
    header.priority = packet.priority;
    header.timestamp_ns = packet.timestamp_ns;
    header.payload_size = static_cast<uint16_t>(packet.payload.size());

    ByteBuffer header_bytes = header.to_bytes();
    out.clear();
    out.reserve(header_bytes.size() + packet.payload.size());
    out.insert(out.end(), header_bytes.begin(), header_bytes.end());
    out.insert(out.end(), packet.payload.begin(), packet.payload.end());
}

// ---------------------------------------------------------------------------
// Cola: descartes y caducidad (requieren send_mutex_)
// ---------------------------------------------------------------------------

void QuicMultipathTransport::record_drop_locked(size_t level, uint32_t nalu_id, size_t packets) {
    dropped_nalu_ids_.insert(nalu_id);
    while (dropped_nalu_ids_.size() > 128) {
        dropped_nalu_ids_.erase(dropped_nalu_ids_.begin());
    }
    if (level < 4) dropped_nalus_by_level_[level].fetch_add(1);
    dropped_packets_total_.fetch_add(packets);
}

void QuicMultipathTransport::expire_locked(Clock::time_point now) {
    std::vector<DropRecord> expired;
    pending_.collect_expired(now, expired);
    for (const auto& e : expired) {
        record_drop_locked(e.level, e.nalu_id, e.packets);
    }
}

uint64_t QuicMultipathTransport::dropped_nalus(Priority p) const {
    return dropped_nalus_by_level_[level_of(p)].load();
}

void QuicMultipathTransport::print_queue_stats() const {
    std::cout << "[QuicMultipathTransport] NALUs descartadas en cola -> ";
    for (size_t i = 0; i < 4; ++i) {
        std::cout << level_name(i) << "=" << dropped_nalus_by_level_[i].load() << " ";
    }
    std::cout << "| paquetes descartados: " << dropped_packets_total_.load() << std::endl;
}

// ---------------------------------------------------------------------------
// Envío
// ---------------------------------------------------------------------------

int QuicMultipathTransport::send_packet(const NALUPacket& packet) {
    if (closed_.load() || !cnx_alive_.load()) {
        return -1;
    }

    ByteBuffer wire;
    picoquic_datagram_wire(packet, wire);

    if (wire.size() > quic_config::QUIC_DATAGRAM_SAFE_PAYLOAD) {
        std::cerr << "[QuicMultipathTransport] Datagrama demasiado grande ("
                  << wire.size() << " bytes), se descarta." << std::endl;
        return -1;
    }

    const int wire_size = static_cast<int>(wire.size()); // capturado ANTES del move
    const size_t level = level_of(packet.priority);

    {
        std::lock_guard<std::mutex> lock(send_mutex_);

        // Una NALU ya descartada no se completará nunca: no gastar más cola ni aire.
        if (dropped_nalu_ids_.count(packet.nalu_id) != 0) {
            return -1;
        }

        // Backpressure dirigido por prioridad y por NALU completa.
        while (pending_.total_size() >= quic_config::MAX_PENDING_DATAGRAMS) {
            size_t victim_level = 0;
            uint32_t victim_id = 0;
            if (!pending_.pick_victim(victim_level, victim_id)) break;

            // El entrante pierde si es de menor prioridad que TODO lo encolado,
            // o si la víctima es su propia NALU (ya no se puede completar).
            if (level > victim_level || victim_id == packet.nalu_id) {
                size_t removed = pending_.purge_nalu(level, packet.nalu_id);
                record_drop_locked(level, packet.nalu_id, removed + 1);
                return -1;
            }

            size_t removed = pending_.purge_nalu(victim_level, victim_id);
            record_drop_locked(victim_level, victim_id, removed);
        }

        QueuedDatagram d;
        d.data = std::move(wire);
        d.nalu_id = packet.nalu_id;
        d.priority = packet.priority;
        d.enqueued = Clock::now();
        pending_.push(std::move(d));
    }

    kick_sender();

    // Se devuelve el tamaño de aplicación (header+payload) para SenderMetrics.
    return wire_size;
}

void QuicMultipathTransport::send_single_header(const VideoHeader& header) {
    if (closed_.load() || !cnx_alive_.load()) return;
    {
        std::lock_guard<std::mutex> lock(send_mutex_);
        // Antes ignoraba MAX_PENDING_DATAGRAMS: la cola podía crecer sin límite.
        if (pending_.total_size() >= quic_config::MAX_PENDING_DATAGRAMS) {
            dropped_packets_total_.fetch_add(1);
            return;
        }
        QueuedDatagram d;
        d.data = header.to_bytes();
        d.nalu_id = header.nalu_id;
        d.priority = Priority::CRITICAL;
        d.enqueued = Clock::now();
        pending_.push(std::move(d));
    }
    kick_sender();
}

void QuicMultipathTransport::mark_datagram_ready() {
    std::lock_guard<std::mutex> ql(quic_mutex_);
    if (cnx_ == nullptr || !cnx_alive_.load()) return;

    const bool sec_ok = secondary_path_confirmed();
    bool use_primary = true;
    bool use_secondary = false;
    if (sec_ok) {
        switch (active_path_.load()) {
            case ActivePath::PRIMARY:   use_primary = true;  use_secondary = false; break;
            case ActivePath::SECONDARY: use_primary = false; use_secondary = true;  break;
            case ActivePath::BOTH:      use_primary = true;  use_secondary = true;  break;
        }
    }

    picoquic_mark_datagram_ready_path(cnx_, kPrimaryPathId, use_primary ? 1 : 0);
    if (sec_ok) {
        picoquic_mark_datagram_ready_path(cnx_, secondary_path_id_.load(), use_secondary ? 1 : 0);
    }
}

void QuicMultipathTransport::kick_sender() {
    mark_datagram_ready();
    // Sin esto, el hilo de red podría seguir dormido en select() hasta 100 ms
    // antes de ver que hay algo que enviar.
    wake_net_thread();
}

// ---------------------------------------------------------------------------
// Control de path
// ---------------------------------------------------------------------------

void QuicMultipathTransport::set_active_path(ActivePath which) {
    if (!secondary_enabled_ && which != ActivePath::PRIMARY) {
        std::cout << "[QuicMultipathTransport] Multipath deshabilitado "
                  << "(ENABLE_MULTIPATH=false o sin interfaz secundaria): "
                  << "se mantiene el path PRIMARIO." << std::endl;
        return;
    }

    active_path_.store(which);

    {
        std::lock_guard<std::mutex> ql(quic_mutex_);
        apply_path_status_nolock();
    }

    if (!secondary_path_confirmed()) {
        std::cout << "[QuicMultipathTransport] Path solicitado ("
                  << (which == ActivePath::PRIMARY ? "PRIMARIO" :
                      which == ActivePath::SECONDARY ? "SECUNDARIO" : "AMBOS")
                  << "); el secundario aún no está confirmado, se aplicará al confirmarse."
                  << std::endl;
    }

    kick_sender();
}

void QuicMultipathTransport::apply_path_status_nolock() {
    if (cnx_ == nullptr || !cnx_alive_.load() || !secondary_path_confirmed()) {
        return;
    }

    const uint64_t sec_id = secondary_path_id_.load();
    switch (active_path_.load()) {
        case ActivePath::PRIMARY:
            picoquic_set_path_status(cnx_, kPrimaryPathId, picoquic_path_status_available);
            picoquic_set_path_status(cnx_, sec_id, picoquic_path_status_backup);
            std::cout << "[QuicMultipathTransport] Path activo: PRIMARIO ("
                      << primary_ep_.device_name << ")." << std::endl;
            break;
        case ActivePath::SECONDARY:
            picoquic_set_path_status(cnx_, sec_id, picoquic_path_status_available);
            picoquic_set_path_status(cnx_, kPrimaryPathId, picoquic_path_status_backup);
            std::cout << "[QuicMultipathTransport] Path activo: SECUNDARIO ("
                      << secondary_ep_.device_name << ")." << std::endl;
            break;
        case ActivePath::BOTH:
            picoquic_set_path_status(cnx_, kPrimaryPathId, picoquic_path_status_available);
            picoquic_set_path_status(cnx_, sec_id, picoquic_path_status_available);
            std::cout << "[QuicMultipathTransport] Multipath real activo: "
                      << "ambos paths disponibles (picoquic decide balanceo/CC)."
                      << std::endl;
            break;
    }
}

// ---------------------------------------------------------------------------
// Espera a que el handshake termine
// ---------------------------------------------------------------------------

bool QuicMultipathTransport::wait_ready(int timeout_ms) {
    std::unique_lock<std::mutex> lock(ready_mutex_);
    return ready_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                               [this] { return is_ready_.load(); });
}

// ---------------------------------------------------------------------------
// Resolución del unique_path_id del segundo path (requiere quic_mutex_)
// ---------------------------------------------------------------------------

void QuicMultipathTransport::try_resolve_secondary_path_id() {
    if (cnx_ == nullptr || !cnx_alive_.load() || secondary_path_confirmed() || secondary_fd_ < 0) {
        return;
    }

    const auto now = Clock::now();
    if (age_ms(last_resolve_attempt_, now) < 100) return;
    last_resolve_attempt_ = now;

    for (uint64_t candidate = 0; candidate < 8; ++candidate) {
        sockaddr_storage addr{};
        if (picoquic_get_path_addr(cnx_, candidate, 1, &addr) != 0) continue;
        if (addr.ss_family != AF_INET) continue;

        const sockaddr_in* sin = reinterpret_cast<const sockaddr_in*>(&addr);
        char ip_str[INET_ADDRSTRLEN] = {0};
        inet_ntop(AF_INET, &sin->sin_addr, ip_str, sizeof(ip_str));
        if (secondary_ep_.local_ip == ip_str) {
            secondary_path_id_.store(candidate);
            std::cout << "[QuicMultipathTransport] Path secundario confirmado, "
                      << "unique_path_id=" << candidate << std::endl;
            apply_path_status_nolock();
            break;
        }
    }
}

// ---------------------------------------------------------------------------
// Hilo de red
// ---------------------------------------------------------------------------

void QuicMultipathTransport::service_socket(int fd, const PathEndpoint& ep, uint16_t port, int if_index) {
    uint8_t recv_buf[2048];
    sockaddr_storage from{};
    socklen_t from_len = sizeof(from);
    ssize_t n = recvfrom(fd, recv_buf, sizeof(recv_buf), 0,
                          reinterpret_cast<sockaddr*>(&from), &from_len);
    if (n <= 0) return;

    sockaddr_storage local_addr{};
    ip_to_sockaddr(ep.local_ip, port, local_addr);
    picoquic_incoming_packet(quic_, recv_buf, static_cast<size_t>(n),
                              reinterpret_cast<struct sockaddr*>(&from),
                              reinterpret_cast<struct sockaddr*>(&local_addr),
                              if_index, 0, picoquic_current_time());
}

void QuicMultipathTransport::network_thread_main() {
    while (!stop_.load()) {
        int64_t wake_delay;
        {
            std::lock_guard<std::mutex> ql(quic_mutex_);
            wake_delay = picoquic_get_next_wake_delay(quic_, picoquic_current_time(), 100000);
        }
        if (wake_delay < 1000) wake_delay = 1000;

        fd_set read_fds;
        FD_ZERO(&read_fds);
        int maxfd = -1;
        if (primary_fd_ >= 0)   { FD_SET(primary_fd_, &read_fds);   maxfd = std::max(maxfd, primary_fd_); }
        if (secondary_fd_ >= 0) { FD_SET(secondary_fd_, &read_fds); maxfd = std::max(maxfd, secondary_fd_); }
        if (wake_fd_ >= 0)      { FD_SET(wake_fd_, &read_fds);      maxfd = std::max(maxfd, wake_fd_); }

        timeval tv{};
        tv.tv_sec = wake_delay / 1000000;
        tv.tv_usec = wake_delay % 1000000;

        int ready = (maxfd >= 0) ? select(maxfd + 1, &read_fds, nullptr, nullptr, &tv) : 0;

        std::lock_guard<std::mutex> ql(quic_mutex_);

        if (ready > 0) {
            if (wake_fd_ >= 0 && FD_ISSET(wake_fd_, &read_fds)) {
                uint64_t v;
                ssize_t r = read(wake_fd_, &v, sizeof(v));
                (void)r;
            }
            if (primary_fd_ >= 0 && FD_ISSET(primary_fd_, &read_fds)) {
                service_socket(primary_fd_, primary_ep_, primary_port_, primary_if_index_);
            }
            if (secondary_fd_ >= 0 && FD_ISSET(secondary_fd_, &read_fds)) {
                service_socket(secondary_fd_, secondary_ep_, secondary_port_, secondary_if_index_);
            }
        }

        if (cnx_alive_.load() && cnx_ != nullptr) {
            picoquic_state_enum state = picoquic_get_cnx_state(cnx_);
            const bool ready_state = (state == picoquic_state_ready ||
                                      state == picoquic_state_client_ready_start);
            if (ready_state && !is_ready_.load()) {
                set_ready();
            }

            // El probe del segundo path se controla con su propio flag: antes
            // colgaba de !is_ready_, pero el callback picoquic_callback_ready
            // ya lo ponía en true y el probe nunca se ejecutaba.
            if (ready_state && secondary_enabled_ && secondary_fd_ >= 0 && !probe_started_) {
                probe_started_ = true;
                sockaddr_storage local_addr{};
                ip_to_sockaddr(secondary_ep_.local_ip, secondary_port_, local_addr);
                int probe_ret = picoquic_probe_new_path_ex(
                    cnx_,
                    reinterpret_cast<struct sockaddr*>(&server_addr_),
                    reinterpret_cast<struct sockaddr*>(&local_addr),
                    secondary_if_index_,
                    picoquic_current_time(),
                    0);
                if (probe_ret != 0) {
                    std::cerr << "[QuicMultipathTransport] probe_new_path_ex devolvió "
                              << probe_ret << " (revisa que el receptor tenga multipath "
                              << "habilitado también)." << std::endl;
                }
            }

            if (probe_started_ && !secondary_path_confirmed()) {
                try_resolve_secondary_path_id();
            }
        }

        drain_outgoing();
    }
}

void QuicMultipathTransport::drain_outgoing() {
    uint8_t send_buf[2048];
    for (;;) {
        size_t send_length = 0;
        sockaddr_storage addr_to{};
        sockaddr_storage addr_from{};
        int if_index = 0;
        picoquic_connection_id_t log_cid{};
        picoquic_cnx_t* last_cnx = nullptr;
        size_t send_msg_size = 0;

        int ret = picoquic_prepare_next_packet_ex(
            quic_, picoquic_current_time(),
            send_buf, sizeof(send_buf), &send_length,
            &addr_to, &addr_from, &if_index,
            &log_cid, &last_cnx, &send_msg_size);

        if (ret != 0 || send_length == 0) {
            break;
        }

        int fd = select_send_fd(if_index, addr_from);
        if (fd < 0) fd = primary_fd_;

        socklen_t addr_len = (addr_to.ss_family == AF_INET) ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
        ssize_t sent = sendto(fd, send_buf, send_length, 0,
                              reinterpret_cast<sockaddr*>(&addr_to), addr_len);
        if (sent < 0) {
            // EMSGSIZE: paquete > MTU del TUN con DF activo (probe PMTUD).
            // ENOBUFS/EAGAIN: txqueuelen del TUN lleno (el módem no da abasto).
            // En ambos casos el paquete se pierde y QUIC lo trata como pérdida.
            const int err = errno;
            static uint64_t send_errors = 0;
            ++send_errors;
            if ((send_errors & (send_errors - 1)) == 0) { // log en 1,2,4,8,... para no inundar
                std::cerr << "[QuicMultipathTransport] sendto falló (" << std::strerror(err)
                          << "), errores acumulados: " << send_errors << std::endl;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Callback de picoquic (corre en el hilo de red, con quic_mutex_ tomado)
// ---------------------------------------------------------------------------

int QuicMultipathTransport::picoquic_callback_trampoline(picoquic_cnx_t* cnx,
                                                           uint64_t stream_id,
                                                           uint8_t* bytes,
                                                           size_t length,
                                                           picoquic_call_back_event_t event,
                                                           void* callback_ctx,
                                                           void* v_stream_ctx) {
    auto* self = static_cast<QuicMultipathTransport*>(callback_ctx);
    if (self == nullptr) return 0;
    return self->on_picoquic_event(cnx, stream_id, bytes, length, event, v_stream_ctx);
}

int QuicMultipathTransport::on_picoquic_event(picoquic_cnx_t* cnx,
                                               uint64_t stream_id,
                                               uint8_t* bytes,
                                               size_t length,
                                               picoquic_call_back_event_t event,
                                               void* v_stream_ctx) {
    (void)stream_id;
    (void)v_stream_ctx;

    switch (event) {
        case picoquic_callback_prepare_datagram: {
            // Aquí NUNCA se toma quic_mutex_ (ya está tomado por quien llamó a picoquic).
            std::lock_guard<std::mutex> lock(send_mutex_);

            expire_locked(Clock::now());

            QueuedDatagram* next = pending_.peek_next();
            if (next == nullptr) {
                picoquic_provide_datagram_buffer_ex(bytes, 0, picoquic_datagram_not_active);
                break;
            }

            if (next->data.size() > length) {
                // No cabe en este paquete; picoquic reintentará con más espacio.
                // No se hace pop: el orden se respeta en el siguiente intento.
                picoquic_provide_datagram_buffer_ex(bytes, 0, picoquic_datagram_active_any_path);
                break;
            }

            const bool still_pending = pending_.total_size() > 1;
            void* buf = picoquic_provide_datagram_buffer_ex(
                bytes, next->data.size(),
                still_pending ? picoquic_datagram_active_any_path : picoquic_datagram_not_active);

            if (buf != nullptr) {
                std::memcpy(buf, next->data.data(), next->data.size());
            }
            pending_.pop_next();
            break;
        }

        case picoquic_callback_datagram:
            break;

        case picoquic_callback_path_available:
        case picoquic_callback_path_suspended:
        case picoquic_callback_path_deleted:
        case picoquic_callback_path_quality_changed:
            break;

        case picoquic_callback_ready:
            set_ready();
            break;

        case picoquic_callback_close:
        case picoquic_callback_application_close:
        case picoquic_callback_stateless_reset:
            // picoquic libera el cnx poco después: a partir de aquí no se debe
            // volver a usar cnx_.
            cnx_alive_.store(false);
            is_ready_.store(false);
            std::cout << "[QuicMultipathTransport] Conexión QUIC cerrada." << std::endl;
            break;

        default:
            break;
    }

    (void)cnx;
    return 0;
}

// ---------------------------------------------------------------------------
// Cierre
// ---------------------------------------------------------------------------

void QuicMultipathTransport::close() {
    if (closed_.exchange(true)) {
        return;
    }

    // Cierre ordenado: pedir el close a picoquic y dar unos ms al hilo de red
    // para que el CONNECTION_CLOSE realmente salga. Antes se hacía picoquic_free
    // de inmediato y el receptor tenía que esperar al timeout de inactividad.
    if (net_thread_.joinable()) {
        {
            std::lock_guard<std::mutex> ql(quic_mutex_);
            if (cnx_ != nullptr && cnx_alive_.load()) {
                picoquic_close(cnx_, 0);
            }
        }
        for (int i = 0; i < 20; ++i) {
            wake_net_thread();
            if (!cnx_alive_.load()) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
    }

    stop_.store(true);
    wake_net_thread();
    if (net_thread_.joinable()) {
        net_thread_.join();
    }

    print_queue_stats();

    cnx_ = nullptr; // lo libera picoquic_free()
    if (quic_ != nullptr) {
        picoquic_free(quic_);
        quic_ = nullptr;
    }
    if (primary_fd_ >= 0)   { ::close(primary_fd_);   primary_fd_ = -1; }
    if (secondary_fd_ >= 0) { ::close(secondary_fd_); secondary_fd_ = -1; }
    if (wake_fd_ >= 0)      { ::close(wake_fd_);      wake_fd_ = -1; }
}
