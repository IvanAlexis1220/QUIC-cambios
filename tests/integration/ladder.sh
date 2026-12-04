#!/usr/bin/env bash
# Escalera de pruebas de red entre dos nodos en este host (sin root):
#   1. enlace rf0 entre A (10.10.1.1) y B (10.10.1.2)
#   2. ping con DF a varios tamaños (56, 1200, 1344 B)
#   3. quic_probe: handshake QUIC + datagramas, con latencia de un sentido
#
# Uso: tests/integration/ladder.sh <enlace> [opciones]
#   enlace: veth     par veth ideal (sin módem): línea base de QUIC
#           null     rf_modem --backend null (TUN + socket Unix, sin DSP)
#           sim      rf_modem --backend sim (DSP completo + canal AWGN simulado)
#           bladerf  rf_modem con las bladeRF reales (ver RF_ARGS_A / RF_ARGS_B)
#   --snr dB          SNR del canal simulado (sim; default 30)
#   --sim-args "..."  más argumentos de rf_modem en modo sim (ej. "--sim-cfo 2000 --sim-drop 0.01")
#   --netem "..."     disciplina netem en rf0 de ambos nodos, ej. "rate 1200kbit delay 10ms loss 2%"
#   --count N --size B --interval-ms MS   parámetros de quic_probe (200 / 1000 / 20)
#   --min-delivery x  entrega mínima exigida a quic_probe (default 0.99)
#   --video S         además, video real de S segundos: capture_quic -> receiver_nalu_quic
#                     (sin ffplay); mide cuadros decodificados, errores y PSNR.
#                     Fuente: VIDEO_INPUT_FORMAT / VIDEO_INPUT_URL (default lavfi
#                     testsrc 640x480@15). Ej. archivo: VIDEO_INPUT_FORMAT=mov
#                     VIDEO_INPUT_URL=clip.mp4; cámara: v4l2 + /dev/video0 (sin PSNR).
#   --keep            no desmonta los nodos al final (para depurar a mano)
# Variables: BUILD_DIR (default build), RF_ARGS_A / RF_ARGS_B (args extra de rf_modem),
#            QUIC_TEXTLOG_DIR (si se define, log de texto de picoquic por nodo).
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build}"
NODE="$ROOT/scripts/node.sh"
export RUN_DIR="${RUN_DIR:-${XDG_RUNTIME_DIR:-/tmp}/quic-rf-nodes}"

LINK="${1:-}"; shift || true
SNR=30; SIM_ARGS=""; NETEM=""; COUNT=200; SIZE=1000; INTERVAL=20; MIN_DELIVERY=0.99; KEEP=0; VIDEO=0
while [ $# -gt 0 ]; do
    case "$1" in
        --snr) SNR=$2; shift ;;
        --sim-args) SIM_ARGS=$2; shift ;;
        --netem) NETEM=$2; shift ;;
        --count) COUNT=$2; shift ;;
        --size) SIZE=$2; shift ;;
        --interval-ms) INTERVAL=$2; shift ;;
        --min-delivery) MIN_DELIVERY=$2; shift ;;
        --video) VIDEO=$2; shift ;;
        --keep) KEEP=1 ;;
        *) echo "opción desconocida: $1" >&2; exit 1 ;;
    esac
    shift
done
case "$LINK" in veth|null|sim|bladerf) ;; *) sed -n '2,22p' "$0"; exit 1 ;; esac

FAIL=0
pass() { echo "  [OK]   $*"; }
fail() { echo "  [FALLO] $*"; FAIL=1; }

cleanup() {
    [ "$KEEP" = 1 ] && { echo "(--keep: nodos activos; scripts/node.sh down para limpiar)"; return; }
    for n in A B; do [ -f "$RUN_DIR/rf_$n.pid" ] && kill -INT "$(cat "$RUN_DIR/rf_$n.pid")" 2>/dev/null; done
    sleep 1
    "$NODE" down >/dev/null 2>&1   # mata además cualquier proceso que quede dentro de los nodos
}
trap cleanup EXIT

"$NODE" down >/dev/null 2>&1
"$NODE" up >/dev/null || { echo "no se pudieron crear los nodos"; exit 1; }
rm -f "$RUN_DIR"/rf_*.log "$RUN_DIR"/rf_*.pid "$RUN_DIR"/probe_*.log "$RUN_DIR"/link_*

echo "== Enlace: $LINK"
if [ "$LINK" = veth ]; then
    "$NODE" veth >/dev/null
else
    common=(--backend "$LINK" --stats-interval 5)
    [ "$LINK" != bladerf ] && common+=(--sim-snr "$SNR")
    a_args=(--cidr 10.10.1.1/30 --txfreq 910e6 --rxfreq 920e6)
    b_args=(--cidr 10.10.1.2/30 --txfreq 920e6 --rxfreq 910e6)
    if [ "$LINK" != bladerf ]; then
        a_args+=(--link-rx "$RUN_DIR/link_A" --link-tx "$RUN_DIR/link_B")
        b_args+=(--link-rx "$RUN_DIR/link_B" --link-tx "$RUN_DIR/link_A")
    fi
    # shellcheck disable=SC2206
    extra_sim=( $SIM_ARGS ); extra_a=( ${RF_ARGS_A:-} ); extra_b=( ${RF_ARGS_B:-} )
    [ "$LINK" = sim ] || extra_sim=()
    "$NODE" exec A "$BUILD_DIR/rf_modem" "${common[@]}" "${a_args[@]}" "${extra_sim[@]}" "${extra_a[@]}" \
        > "$RUN_DIR/rf_A.log" 2>&1 &
    echo $! > "$RUN_DIR/rf_A.pid"
    "$NODE" exec B "$BUILD_DIR/rf_modem" "${common[@]}" "${b_args[@]}" "${extra_sim[@]}" "${extra_b[@]}" \
        > "$RUN_DIR/rf_B.log" 2>&1 &
    echo $! > "$RUN_DIR/rf_B.pid"
    for _ in $(seq 100); do
        "$NODE" exec A ip link show rf0 2>/dev/null | grep -q UP && \
        "$NODE" exec B ip link show rf0 2>/dev/null | grep -q UP && break
        sleep 0.1
    done
    if ! "$NODE" exec B ip link show rf0 2>/dev/null | grep -q UP; then
        echo "rf_modem no levantó rf0. Logs:"; tail -n 5 "$RUN_DIR"/rf_*.log; exit 1
    fi
    grep -h "Radio:\|Módem nulo" "$RUN_DIR"/rf_A.log "$RUN_DIR"/rf_B.log | sed 's/^/  /'
fi
if [ -n "$NETEM" ]; then
    for n in A B; do
        # shellcheck disable=SC2086
        "$NODE" exec "$n" tc qdisc replace dev rf0 root netem $NETEM || fail "tc netem en $n"
    done
    echo "  netem: $NETEM"
fi

# Calentamiento: los primeros paquetes tras levantar el enlace no cuentan.
"$NODE" exec A ping -c 3 -i 0.3 -W 1 10.10.1.2 >/dev/null 2>&1
echo "== Ping A -> B (DF activado)"
for s in 56 1200 1344; do
    out=$("$NODE" exec A ping -M do -c 10 -i 0.2 -W 3 -s "$s" 10.10.1.2 2>&1 | grep -E "packet loss|rtt")
    loss=$(echo "$out" | grep -oE "[0-9.]+% packet loss" | cut -d% -f1)
    rtt=$(echo "$out" | grep -oE "= [0-9.]+/[0-9.]+" | cut -d/ -f2)
    if [ -n "$loss" ] && awk "BEGIN{exit !($loss <= 20)}"; then
        pass "ping $s B (IP $((s + 28)) B): pérdida ${loss}%, rtt medio ${rtt:-?} ms"
    else
        fail "ping $s B (IP $((s + 28)) B): pérdida ${loss:-100}%"
    fi
done

echo "== QUIC: quic_probe ($COUNT datagramas de $SIZE B + cabecera, cada ${INTERVAL} ms)"
envA=(); envB=()
if [ -n "${QUIC_TEXTLOG_DIR:-}" ]; then
    mkdir -p "$QUIC_TEXTLOG_DIR"
    envA=(env QUIC_TEXTLOG="$QUIC_TEXTLOG_DIR/client_A.log"); envB=(env QUIC_TEXTLOG="$QUIC_TEXTLOG_DIR/server_B.log")
fi
( cd "$ROOT" && "$NODE" exec B "${envB[@]}" "$BUILD_DIR/quic_probe" server --idle-exit 5 --duration 120 \
    --min-delivery "$MIN_DELIVERY" > "$RUN_DIR/probe_B.log" 2>&1 ) &
srv=$!
sleep 0.5
( cd "$ROOT" && "$NODE" exec A "${envA[@]}" "$BUILD_DIR/quic_probe" client --count "$COUNT" --size "$SIZE" \
    --interval-ms "$INTERVAL" --handshake-timeout 30 > "$RUN_DIR/probe_A.log" 2>&1 )
crc=$?
wait $srv; src=$?
cres=$(grep PROBE_RESULT "$RUN_DIR/probe_A.log"); sres=$(grep PROBE_RESULT "$RUN_DIR/probe_B.log")
if [ $crc -eq 0 ]; then pass "handshake: $(echo "$cres" | grep -oE 'handshake_ms=[0-9.]+')"; else fail "handshake: $cres"; fi
if [ $src -eq 0 ]; then pass "datagramas: $(echo "$sres" | cut -d' ' -f4-)"; else fail "datagramas: ${sres:-sin resultado}"; fi

if [ "$VIDEO" != 0 ]; then
    SRC_FMT="${VIDEO_INPUT_FORMAT:-lavfi}"
    SRC="${VIDEO_INPUT_URL:-testsrc=size=640x480:rate=15}"
    # Ruta relativa a un archivo: absoluta antes de cambiar de directorio.
    [ -e "$SRC" ] && SRC="$(realpath "$SRC")"
    echo "== Video: capture_quic -> receiver_nalu_quic ($VIDEO s de [$SRC_FMT] $SRC -> 640 px @15, H.264)"
    SRC_OK=1
    if [ "$SRC_FMT" != lavfi ] && [ ! -e "$SRC" ] && [[ "$SRC" != *://* ]]; then
        fail "video: no existe la fuente '$SRC'"; SRC_OK=0
    fi
fi
if [ "$VIDEO" != 0 ] && [ "$SRC_OK" = 1 ]; then
    # Duración efectiva: un archivo más corto que --video termina antes.
    dur=$VIDEO
    if [ -f "$SRC" ]; then
        fdur=$(ffprobe -v error -show_entries format=duration -of csv=p=0 "$SRC" 2>/dev/null | cut -d. -f1)
        [ -n "$fdur" ] && [ "$fdur" -lt "$dur" ] && dur=$fdur
    fi
    rm -f "$RUN_DIR/rx.h264"
    # exec: $rcv es el PID del propio receptor (no de un subshell, que en
    # segundo plano ignora SIGINT y lo dejaba colgado).
    ( cd "$ROOT" && exec "$NODE" exec B env RECEIVER_NO_PLAY=1 RECEIVER_OUTPUT="$RUN_DIR/rx.h264" \
        "$BUILD_DIR/receiver_nalu_quic" > "$RUN_DIR/video_B.log" 2>&1 ) &
    rcv=$!
    sleep 0.5
    ( cd "$ROOT" && "$NODE" exec A env VIDEO_INPUT_FORMAT="$SRC_FMT" VIDEO_INPUT_URL="$SRC" \
        VIDEO_SLICE_MAX_SIZE="${VIDEO_SLICE_MAX_SIZE:-}" VIDEO_INTRA_REFRESH="${VIDEO_INTRA_REFRESH:-}" \
        VIDEO_INPUT_DURATION="$VIDEO" "$BUILD_DIR/capture_quic" < /dev/null > "$RUN_DIR/video_A.log" 2>&1 )
    sleep 2
    kill -TERM $rcv 2>/dev/null
    for _ in $(seq 50); do kill -0 $rcv 2>/dev/null || break; sleep 0.1; done
    kill -KILL $rcv 2>/dev/null; wait $rcv 2>/dev/null
    expected=$((dur * 15))
    frames=$(ffprobe -v error -count_frames -select_streams v:0 -show_entries stream=nb_read_frames \
             -of csv=p=0 "$RUN_DIR/rx.h264" 2>/dev/null | tr -d ' ,')
    # PSNR contra la fuente pasada por el mismo escalado/fps que usa el emisor.
    # Solo para fuentes reproducibles (lavfi o archivo), no cámaras en vivo.
    psnr="n/a (fuente en vivo)"
    if [ "$SRC_FMT" = lavfi ] || [ -f "$SRC" ]; then
        psnr=$(ffmpeg -hide_banner -nostats -i "$RUN_DIR/rx.h264" -f "$SRC_FMT" -i "$SRC" \
               -lavfi "[1:v]scale=640:-2,fps=15,format=yuv420p[ref];[0:v][ref]psnr" \
               -frames:v "${frames:-0}" -f null - 2>&1 | grep -oE "average:[0-9.inf]+" | cut -d: -f2)
        psnr="${psnr:-?} dB"
    fi
    decerr=$(ffmpeg -hide_banner -v error -i "$RUN_DIR/rx.h264" -f null - 2>&1 | wc -l)
    sent=$(grep -E "^nalus_sent" "$RUN_DIR/video_A.log" | grep -oE "[0-9]+$")
    drops=$(grep -E "NALUs descartadas en cola" "$RUN_DIR/video_A.log" | sed 's/.*-> //')
    echo "  emisor: NALUs enviadas=${sent:-?}; descartadas en cola: ${drops:-?}"
    grep -E "incompletas abandonadas|saltadas por timeout" "$RUN_DIR/video_B.log" | sed 's/^/  receptor: /'
    if [ -n "$frames" ] && [ "$frames" -ge $((expected * 8 / 10)) ]; then
        pass "video: $frames/$expected cuadros decodificados, errores del decodificador: $decerr, PSNR medio $psnr (vs. fuente; baja si se pierden cuadros)"
    else
        fail "video: ${frames:-0}/$expected cuadros decodificados (PSNR $psnr)"
        echo "  últimas líneas del emisor ($RUN_DIR/video_A.log):"; tail -n 5 "$RUN_DIR/video_A.log" | sed 's/^/    /'
    fi
fi

if [ "$LINK" != veth ]; then
    echo "== Estadísticas finales del módem"
    for n in A B; do kill "$(cat "$RUN_DIR/rf_$n.pid")" 2>/dev/null; done
    sleep 1
    for n in A B; do echo "  nodo $n:"; grep -E "^\[rf_modem\] (TX|Calidad|Niveles)" "$RUN_DIR/rf_$n.log" | tail -3 | sed 's/^/    /'; done
fi
echo "Logs en $RUN_DIR"
[ $FAIL -eq 0 ] && echo "RESULTADO: OK" || echo "RESULTADO: FALLO"
exit $FAIL
