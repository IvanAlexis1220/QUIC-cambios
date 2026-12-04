#!/usr/bin/env bash
# Dos "nodos" de red aislados en ESTE host, sin root:
#   nodo A = namespace de red propio dentro de un namespace de usuario nuevo
#   nodo B = otro namespace de red, propiedad del MISMO namespace de usuario
# Dentro de cada uno somos "root" (CAP_NET_ADMIN): rf_modem puede crear su TUN,
# correr `ip` y `tc`. Las IPs 10.10.1.1 y 10.10.1.2 quedan en hosts lógicos
# distintos, así que el tráfico entre ellos SÍ pasa por rf0 (en el mismo
# namespace el kernel lo mandaría por loopback).
#
#   scripts/node.sh up              crea los dos nodos
#   scripts/node.sh exec A cmd...   corre cmd dentro del nodo A (o B)
#   scripts/node.sh veth            une A y B con un par veth "rf0" ideal (sin módem)
#   scripts/node.sh status | down
#
# Los sockets Unix (canal simulado de rf_modem) no dependen del namespace de
# red, así que dos rf_modem en nodos distintos se ven a través de $RUN_DIR.
set -euo pipefail
RUN_DIR="${RUN_DIR:-${XDG_RUNTIME_DIR:-/tmp}/quic-rf-nodes}"
mkdir -p "$RUN_DIR"

pid_of() { cat "$RUN_DIR/node_$1.pid" 2>/dev/null || true; }
alive() { local p; p=$(pid_of "$1"); [ -n "$p" ] && kill -0 "$p" 2>/dev/null; }
enter() { local n=$1; shift; nsenter --preserve-credentials -t "$(pid_of "$n")" -U -n -- "$@"; }

case "${1:-}" in
up)
    if alive A && alive B; then echo "nodos ya activos (A=$(pid_of A) B=$(pid_of B))"; exit 0; fi
    "$0" down >/dev/null 2>&1 || true
    setsid unshare --user --map-root-user --net -- sleep infinity </dev/null >/dev/null 2>&1 &
    echo $! > "$RUN_DIR/node_A.pid"
    for _ in $(seq 50); do [ -e "/proc/$(pid_of A)/ns/net" ] && \
        [ "$(readlink /proc/$(pid_of A)/ns/net)" != "$(readlink /proc/self/ns/net)" ] && break; sleep 0.05; done
    setsid nsenter --preserve-credentials -t "$(pid_of A)" -U -n -- unshare --net -- sleep infinity \
        </dev/null >/dev/null 2>&1 &
    echo $! > "$RUN_DIR/node_B.pid"
    for _ in $(seq 50); do
        [ "$(readlink /proc/$(pid_of B)/ns/net 2>/dev/null)" != "$(readlink /proc/$(pid_of A)/ns/net)" ] && break
        sleep 0.05
    done
    enter A ip link set lo up
    enter B ip link set lo up
    echo "nodos activos: A=$(pid_of A) B=$(pid_of B) (RUN_DIR=$RUN_DIR)"
    ;;
exec)
    n=${2:?falta A o B}; shift 2
    alive "$n" || { echo "el nodo $n no está activo (scripts/node.sh up)" >&2; exit 1; }
    # exec: el PID de este script pasa a ser el del programa (nsenter no hace
    # fork), así quien lo lanzó en segundo plano puede matarlo con $!.
    exec nsenter --preserve-credentials -t "$(pid_of "$n")" -U -n -- "$@"
    ;;
veth)
    enter A ip link add rf0 type veth peer name rf0b netns "$(pid_of B)"
    enter A sh -c 'ip addr add 10.10.1.1/30 dev rf0 && ip link set rf0 mtu 1400 up'
    enter B sh -c 'ip link set rf0b name rf0 && ip addr add 10.10.1.2/30 dev rf0 && ip link set rf0 mtu 1400 up'
    echo "veth rf0: A=10.10.1.1 <-> B=10.10.1.2"
    ;;
status)
    for n in A B; do
        if alive "$n"; then echo "nodo $n: pid $(pid_of "$n")"; enter "$n" ip -br addr; else echo "nodo $n: inactivo"; fi
    done
    ;;
down)
    # Primero TODO proceso que siga dentro de los namespaces de los nodos (un
    # rf_modem huérfano seguiría transmitiendo aunque el nodo "desaparezca").
    for n in A B; do
        p=$(pid_of "$n"); [ -n "$p" ] || continue
        ns=$(readlink "/proc/$p/ns/net" 2>/dev/null) || continue
        victims=()
        for d in /proc/[0-9]*; do
            q=${d#/proc/}
            [ "$q" = "$p" ] && continue
            [ "$(readlink "$d/ns/net" 2>/dev/null)" = "$ns" ] && victims+=("$q")
        done
        if [ ${#victims[@]} -gt 0 ]; then
            kill -INT "${victims[@]}" 2>/dev/null || true
            for _ in $(seq 30); do
                alive_v=0; for q in "${victims[@]}"; do kill -0 "$q" 2>/dev/null && alive_v=1; done
                [ $alive_v = 0 ] && break; sleep 0.1
            done
            kill -KILL "${victims[@]}" 2>/dev/null || true
        fi
    done
    for n in B A; do p=$(pid_of "$n"); [ -n "$p" ] && kill "$p" 2>/dev/null || true; rm -f "$RUN_DIR/node_$n.pid"; done
    echo "nodos detenidos"
    ;;
*)
    sed -n '2,20p' "$0"; exit 1 ;;
esac
