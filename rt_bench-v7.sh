#!/usr/bin/env bash
# ==============================================================================
# rt_bench-v7.sh — исправленный скрипт управления и запуска cluster_timer_raw
# Исправления:
#   - AGGRESSIVE=1 по умолчанию (настройки NIC применяются всегда);
#   - раздельные вызовы ethtool -C (rx-usecs 0, tx-usecs 0, adaptive-rx/tx off),
#     чтобы карта с Adaptive RX: n/a не отклоняла всю команду целиком;
#   - раздельные вызовы ethtool -K (gro, lro, tso, gso off);
#   - автопоиск cluster_timer_raw-v4.c или cluster_timer_raw.c рядом со скриптом.
# ==============================================================================
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
if [[ -f "${SCRIPT_DIR}/cluster_timer_raw-v4.c" ]]; then
    SRC_FILE="${SCRIPT_DIR}/cluster_timer_raw-v4.c"
else
    SRC_FILE="${SCRIPT_DIR}/cluster_timer_raw.c"
fi
BIN_FILE="${SCRIPT_DIR}/cluster_timer_raw"
GRUB_FILE="/etc/default/grub"
GRUB_BAK="/etc/default/grub.rt_bench.bak"

CLEANED=0
LOCAL_CLEANED=0
PIDS=()
ORIG_RT=""
ORIG_STAT=""
ORIG_DIRTY_WB=""
ORIG_DIRTY_EXP=""
ORIG_NUMA=""
ORIG_BP=""
ORIG_BR=""
ORIG_GOV=""
ORIG_MIN_F=""
ORIG_NO_TURBO=""
IRQB_WAS_ACTIVE=0
HAD_SWAP=0
SAVED_IRQS=()
SAVED_RPS=()

usage() {
    cat <<'EOF'
Использование:
  sudo ./rt_bench-v7.sh local [PEERS=3] [BLOCK=2048] [RUN_SEC=30]
      Локальный тест на одном ПК (через veth / мост без STP и netfilter).

  sudo ./rt_bench-v7.sh setup [--cpus LIST] [--reboot]
      Изолирует физическое ядро (не 0) в GRUB для стенда из 2..10 ПК.

  sudo ./rt_bench-v7.sh status
      Проверяет изоляцию CPU, nohz_full, частоты, C-states, IRQ и скорость NIC.

  sudo ./rt_bench-v7.sh run <ID> <PEERS> [BLOCK=2048] [RUN_SEC=300] [--iface IFACE] [--cpu CPU] [--no-aggressive] [флаги...]
      Компилирует C-файл, применяет RT-настройки ОС и NIC (включая ethtool -C/-K),
      проводит замер и откатывает временные настройки после завершения.

  sudo ./rt_bench-v7.sh revert [--reboot]
      Откатывает изменения в /etc/default/grub.
EOF
}

require_root() {
    if [[ ${EUID:-$(id -u)} -ne 0 ]]; then
        echo "Ошибка: запустите скрипт через sudo." >&2
        exit 1
    fi
}

ensure_built() {
    if [[ ! -f "$SRC_FILE" ]]; then
        echo "Ошибка: рядом со скриптом не найден файл ${SRC_FILE}" >&2
        exit 1
    fi
    if [[ ! -x "$BIN_FILE" || "$SRC_FILE" -nt "$BIN_FILE" ]]; then
        echo "[build] Компилируем ${SRC_FILE} -> ${BIN_FILE}..." >&2
        gcc -O3 -march=native -flto -Wall -Wextra -o "$BIN_FILE" "$SRC_FILE" -lm
    fi
}

expand_cpu_list() {
    local spec="$1" out=() part a b i
    IFS=',' read -ra parts <<< "$spec"
    for part in "${parts[@]}"; do
        [[ -z "$part" ]] && continue
        if [[ "$part" == *-* ]]; then
            a="${part%-*}"; b="${part#*-}"
            for ((i = a; i <= b; i++)); do out+=("$i"); done
        else
            out+=("$part")
        fi
    done
    local IFS=','; echo "${out[*]}"
}

pick_isolation_cpus() {
    local cores; cores="$(nproc)"
    [[ "$cores" -lt 2 ]] && { echo ""; return 1; }
    local best_group="" cpu_dir sibs expanded
    for cpu_dir in /sys/devices/system/cpu/cpu[0-9]*; do
        [[ -f "${cpu_dir}/topology/thread_siblings_list" ]] || continue
        sibs="$(cat "${cpu_dir}/topology/thread_siblings_list")"
        expanded="$(expand_cpu_list "$sibs")"
        [[ ",${expanded}," == *",0,"* ]] && continue
        best_group="$expanded"
    done
    [[ -z "$best_group" ]] && best_group="$((cores - 1))"
    echo "$best_group"
}

detect_run_cpu() {
    local iso=""
    [[ -r /sys/devices/system/cpu/isolated ]] && iso="$(tr -d ' \t\n' < /sys/devices/system/cpu/isolated)"
    if [[ -n "$iso" ]]; then
        local exp; exp="$(expand_cpu_list "$iso")"
        echo "${exp%%,*}"; return 0
    fi
    local cores; cores="$(nproc)"
    if [[ "$cores" -ge 3 ]]; then echo "2"; elif [[ "$cores" -eq 2 ]]; then echo "1"; else echo "0"; fi
}

detect_eth_iface() {
    local dev name state carrier fallback=""
    for dev in /sys/class/net/*; do
        [[ -e "$dev" ]] || continue
        name="$(basename "$dev")"
        case "$name" in lo|wl*|ww*|docker*|br-*|br_test|veth*|virbr*|tun*|tap*|wg*|zt*|tailscale*) continue ;; esac
        [[ -d "${dev}/wireless" ]] && continue
        state="$(cat "${dev}/operstate" 2>/dev/null || echo down)"
        carrier="$(cat "${dev}/carrier" 2>/dev/null || echo 0)"
        if [[ "$state" == "up" && "$carrier" == "1" ]]; then
            [[ "$name" != enx* ]] && { echo "$name"; return 0; }
            [[ -z "$fallback" ]] && fallback="$name"
        fi
    done
    [[ -n "$fallback" ]] && { echo "$fallback"; return 0; }
    return 1
}

update_grub_cfg() {
    if command -v update-grub >/dev/null 2>&1; then
        update-grub
    elif command -v grub-mkconfig >/dev/null 2>&1 && [[ -d /boot/grub ]]; then
        grub-mkconfig -o /boot/grub/grub.cfg
    elif command -v grub2-mkconfig >/dev/null 2>&1 && [[ -d /boot/grub2 ]]; then
        grub2-mkconfig -o /boot/grub2/grub.cfg
    else
        echo "Предупреждение: утилита update-grub не найдена." >&2
        return 1
    fi
}

cmd_setup() {
    require_root
    local custom_cpus="" do_reboot=0
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --cpus)   custom_cpus="${2:-}"; shift 2 ;;
            --reboot) do_reboot=1; shift ;;
            -h|--help) usage; exit 0 ;;
            *) echo "Неизвестный аргумент: $1" >&2; exit 1 ;;
        esac
    done

    local iso_cpus
    if [[ -n "$custom_cpus" ]]; then
        iso_cpus="$(expand_cpu_list "$custom_cpus")"
    else
        iso_cpus="$(pick_isolation_cpus)" || { echo "Ошибка: только 1 ядро CPU." >&2; exit 1; }
    fi
    [[ ",${iso_cpus}," == *",0,"* ]] && { echo "Ошибка: нельзя изолировать CPU 0." >&2; exit 1; }
    [[ -f "$GRUB_FILE" ]] || { echo "Ошибка: $GRUB_FILE не найден." >&2; exit 1; }

    if [[ ! -f "$GRUB_BAK" ]]; then
        cp -a "$GRUB_FILE" "$GRUB_BAK"
        echo "[setup] Резервная копия: $GRUB_BAK"
    fi

    local current_line="" cleaned="" tok
    if grep -qE '^GRUB_CMDLINE_LINUX_DEFAULT=' "$GRUB_FILE"; then
        current_line="$(grep -E '^GRUB_CMDLINE_LINUX_DEFAULT=' "$GRUB_FILE" | tail -n 1 | sed -E 's/^GRUB_CMDLINE_LINUX_DEFAULT="(.*)"$/\1/')"
    fi
    for tok in $current_line; do
        case "$tok" in
            isolcpus=*|nohz_full=*|rcu_nocbs=*|irqaffinity=*|intel_idle.max_cstate=*|processor.max_cstate=*|nmi_watchdog=*|nosoftlockup) continue ;;
            *) cleaned="${cleaned:+${cleaned} }${tok}" ;;
        esac
    done

    local rt_params="isolcpus=${iso_cpus} nohz_full=${iso_cpus} rcu_nocbs=${iso_cpus} irqaffinity=0 intel_idle.max_cstate=0 processor.max_cstate=1 nmi_watchdog=0 nosoftlockup"
    local new_val="${cleaned:+${cleaned} }${rt_params}"
    if grep -qE '^GRUB_CMDLINE_LINUX_DEFAULT=' "$GRUB_FILE"; then
        sed -i -E "s|^GRUB_CMDLINE_LINUX_DEFAULT=.*|GRUB_CMDLINE_LINUX_DEFAULT=\"${new_val}\"|" "$GRUB_FILE"
    else
        echo "GRUB_CMDLINE_LINUX_DEFAULT=\"${new_val}\"" >> "$GRUB_FILE"
    fi

    echo "[setup] Изолируемые CPU: ${iso_cpus}"
    update_grub_cfg
    if [[ "$do_reboot" -eq 1 ]]; then
        echo "[setup] Перезагрузка через 3 секунды..."
        sleep 3; reboot
    else
        echo "[setup] Готово. Выполните: sudo reboot"
    fi
}

cmd_revert() {
    require_root
    local do_reboot=0
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --reboot) do_reboot=1; shift ;;
            *) echo "Неизвестный аргумент: $1" >&2; exit 1 ;;
        esac
    done
    if [[ -f "$GRUB_BAK" ]]; then
        cp -a "$GRUB_BAK" "$GRUB_FILE"
        echo "[revert] Восстановлен $GRUB_FILE"
    elif [[ -f "$GRUB_FILE" ]]; then
        local current_line cleaned="" tok
        current_line="$(grep -E '^GRUB_CMDLINE_LINUX_DEFAULT=' "$GRUB_FILE" | tail -n 1 | sed -E 's/^GRUB_CMDLINE_LINUX_DEFAULT="(.*)"$/\1/')"
        for tok in $current_line; do
            case "$tok" in
                isolcpus=*|nohz_full=*|rcu_nocbs=*|irqaffinity=*|intel_idle.max_cstate=*|processor.max_cstate=*|nmi_watchdog=*|nosoftlockup) continue ;;
                *) cleaned="${cleaned:+${cleaned} }${tok}" ;;
            esac
        done
        sed -i -E "s|^GRUB_CMDLINE_LINUX_DEFAULT=.*|GRUB_CMDLINE_LINUX_DEFAULT=\"${cleaned}\"|" "$GRUB_FILE"
    fi
    update_grub_cfg
    echo "[revert] Готово. Выполните: sudo reboot"
    [[ "$do_reboot" -eq 1 ]] && { sleep 2; reboot; }
}

cmd_status() {
    echo "=== Состояние узла $(hostname) ==="
    echo "Ядер CPU:            $(nproc)"
    echo "Изолированные CPU:   $(cat /sys/devices/system/cpu/isolated 2>/dev/null || echo 'нет')"
    echo "nohz_full:           $(cat /sys/devices/system/cpu/nohz_full 2>/dev/null || echo 'нет')"
    echo "nmi_watchdog:        $(cat /proc/sys/kernel/nmi_watchdog 2>/dev/null || echo '?')"
    echo "sched_rt_runtime_us: $(sysctl -n kernel.sched_rt_runtime_us 2>/dev/null || echo '?')"
    echo "irqbalance:          $(systemctl is-active irqbalance 2>/dev/null || echo 'остановлен')"
    local c; c="$(detect_run_cpu)"
    if [[ -d "/sys/devices/system/cpu/cpu${c}/cpufreq" ]]; then
        echo "CPU${c} governor:       $(cat /sys/devices/system/cpu/cpu${c}/cpufreq/scaling_governor 2>/dev/null || echo '?')"
        echo "CPU${c} freq (кГц):    $(cat /sys/devices/system/cpu/cpu${c}/cpufreq/scaling_cur_freq 2>/dev/null || echo '?') / $(cat /sys/devices/system/cpu/cpu${c}/cpufreq/cpuinfo_max_freq 2>/dev/null || echo '?')"
    fi
    echo ""
    echo "=== Сетевые интерфейсы ==="
    ip -br link
    local auto_if
    if auto_if="$(detect_eth_iface)"; then
        echo "Автовыбранный интерфейс: ${auto_if}"
        command -v ethtool >/dev/null 2>&1 && ethtool "$auto_if" 2>/dev/null | grep -E "Speed:|Duplex:|Link detected:" || true
    fi
}

cleanup_local() {
    [[ "${LOCAL_CLEANED:-0}" -eq 1 ]] && return 0
    LOCAL_CLEANED=1
    echo ""
    echo "[local] Останавливаем узлы и удаляем виртуальные интерфейсы..."
    for p in "${PIDS[@]:-}"; do kill -INT "$p" 2>/dev/null || true; done
    wait 2>/dev/null || true
    for ((i = 0; i < 32; i++)); do ip link del "veth_h${i}" 2>/dev/null || true; done
    ip link del br_test 2>/dev/null || true
    sysctl -q -w kernel.sched_rt_runtime_us=950000 2>/dev/null || true
    systemctl start irqbalance 2>/dev/null || true
    echo "[local] Готово."
}

cmd_local() {
    require_root
    local PEERS="${1:-3}"
    local BLOCK="${2:-2048}"
    local RUN_SEC="${3:-30}"
    ensure_built

    LOCAL_CLEANED=0
    PIDS=()
    trap cleanup_local EXIT

    systemctl stop irqbalance 2>/dev/null || true
    for p in /proc/irq/[0-9]*/smp_affinity_list; do [[ -w "$p" ]] && echo 0 > "$p" 2>/dev/null || true; done
    sysctl -q -w kernel.sched_rt_runtime_us=-1 2>/dev/null || true

    for d in /sys/devices/system/cpu/cpu[0-9]*/cpufreq; do
        [[ -d "$d" ]] || continue
        [[ -w "$d/scaling_governor" ]] && echo performance > "$d/scaling_governor" 2>/dev/null || true
        maxf="$(cat "$d/cpuinfo_max_freq" 2>/dev/null || true)"
        [[ -n "$maxf" && -w "$d/scaling_min_freq" ]] && echo "$maxf" > "$d/scaling_min_freq" 2>/dev/null || true
    done

    local cores; cores="$(nproc)"

    if [[ "$PEERS" -eq 2 ]]; then
        echo "[local] Прямая veth-пара без моста (2 узла, блок ${BLOCK} Б, ${RUN_SEC} с)..."
        ip link del veth_h0 2>/dev/null || true
        ip link add veth_h0 type veth peer name veth_n0
        ip link set veth_h0 mtu 9000 up; ip link set veth_n0 mtu 9000 up
        ip link set dev veth_h0 allmulticast on; ip link set dev veth_n0 allmulticast on

        local c1=$(( cores > 2 ? 2 : 1 ))
        local c0=$(( cores > 3 ? 3 : 1 ))
        "$BIN_FILE" --id 1 --peers 2 --iface veth_h0 --block "$BLOCK" --run "$RUN_SEC" \
                    --skip 1000 --cpu "$c1" --prio 0 --busy-us 0 --no-qdisc-bypass --allow-cstates \
                    --csv "${SCRIPT_DIR}/local_node1_${BLOCK}b.csv" >/dev/null 2>&1 &
        PIDS+=($!)

        "$BIN_FILE" --id 0 --peers 2 --iface veth_n0 --block "$BLOCK" --run "$RUN_SEC" \
                    --skip 1000 --cpu "$c0" --prio 0 --busy-us 0 --no-qdisc-bypass --allow-cstates \
                    --csv "${SCRIPT_DIR}/local_node0_${BLOCK}b.csv"
    else
        echo "[local] Мост br_test без STP/snooping/netfilter (${PEERS} узлов, блок ${BLOCK} Б, ${RUN_SEC} с)..."
        ip link del br_test 2>/dev/null || true
        ip link add br_test type bridge stp_state 0 forward_delay 0 ageing_time 0 mcast_snooping 0
        ip link set br_test mtu 9000 txqueuelen 10000 up
        sysctl -q -w net.bridge.bridge-nf-call-iptables=0 net.bridge.bridge-nf-call-ip6tables=0 2>/dev/null || true

        for ((i = 0; i < PEERS; i++)); do
            ip link del "veth_h${i}" 2>/dev/null || true
            ip link add "veth_h${i}" type veth peer name "veth_n${i}"
            ip link set "veth_h${i}" mtu 9000 master br_test up
            ip link set "veth_n${i}" mtu 9000 up
            ip link set dev "veth_n${i}" allmulticast on
        done

        local step=$(( cores >= 6 ? 2 : 1 ))
        for ((i = 1; i < PEERS; i++)); do
            local cpu_id=$(( (i * step) % cores ))
            "$BIN_FILE" --id "$i" --peers "$PEERS" --iface "veth_n${i}" --block "$BLOCK" --run "$RUN_SEC" \
                        --skip 500 --cpu "$cpu_id" --prio 0 --busy-us 0 --no-qdisc-bypass --allow-cstates \
                        --csv "${SCRIPT_DIR}/local_node${i}_${BLOCK}b.csv" >/dev/null 2>&1 &
            PIDS+=($!)
        done

        "$BIN_FILE" --id 0 --peers "$PEERS" --iface "veth_n0" --block "$BLOCK" --run "$RUN_SEC" \
                    --skip 500 --cpu 0 --prio 0 --busy-us 0 --no-qdisc-bypass --allow-cstates \
                    --csv "${SCRIPT_DIR}/local_node0_${BLOCK}b.csv"
    fi
}

cleanup() {
    [[ "${CLEANED:-0}" -eq 1 ]] && return 0
    CLEANED=1
    echo ""
    echo "[cleanup] Возвращаем временные настройки ОС..."
    [[ -n "${ORIG_RT:-}" ]]        && sysctl -q -w "kernel.sched_rt_runtime_us=${ORIG_RT}" 2>/dev/null || true
    [[ -n "${ORIG_STAT:-}" ]]      && sysctl -q -w "vm.stat_interval=${ORIG_STAT}" 2>/dev/null || true
    [[ -n "${ORIG_DIRTY_WB:-}" ]]  && sysctl -q -w "vm.dirty_writeback_centisecs=${ORIG_DIRTY_WB}" 2>/dev/null || true
    [[ -n "${ORIG_DIRTY_EXP:-}" ]] && sysctl -q -w "vm.dirty_expire_centisecs=${ORIG_DIRTY_EXP}" 2>/dev/null || true
    [[ -n "${ORIG_NUMA:-}" ]]      && sysctl -q -w "kernel.numa_balancing=${ORIG_NUMA}" 2>/dev/null || true
    [[ -n "${ORIG_BP:-}" ]]        && sysctl -q -w "net.core.busy_poll=${ORIG_BP}" 2>/dev/null || true
    [[ -n "${ORIG_BR:-}" ]]        && sysctl -q -w "net.core.busy_read=${ORIG_BR}" 2>/dev/null || true
    [[ -n "${ORIG_NO_TURBO:-}" && -w /sys/devices/system/cpu/intel_pstate/no_turbo ]] && \
        echo "$ORIG_NO_TURBO" > /sys/devices/system/cpu/intel_pstate/no_turbo 2>/dev/null || true

    for entry in "${SAVED_IRQS[@]:-}"; do
        [[ -z "$entry" ]] && continue
        [[ -w "/proc/irq/${entry%%:*}/smp_affinity_list" ]] && echo "${entry#*:}" > "/proc/irq/${entry%%:*}/smp_affinity_list" 2>/dev/null || true
    done
    for entry in "${SAVED_RPS[@]:-}"; do
        [[ -z "$entry" ]] && continue
        [[ -w "${entry%%:*}" ]] && echo "${entry#*:}" > "${entry%%:*}" 2>/dev/null || true
    done
    for d in /sys/devices/system/cpu/cpu[0-9]*/cpufreq; do
        [[ -d "$d" ]] || continue
        [[ -n "${ORIG_GOV:-}" && -w "$d/scaling_governor" ]] && echo "$ORIG_GOV" > "$d/scaling_governor" 2>/dev/null || true
        [[ -n "${ORIG_MIN_F:-}" && -w "$d/scaling_min_freq" ]] && echo "$ORIG_MIN_F" > "$d/scaling_min_freq" 2>/dev/null || true
    done
    [[ "${IRQB_WAS_ACTIVE:-0}" -eq 1 ]] && systemctl start irqbalance 2>/dev/null || true
    [[ "${HAD_SWAP:-0}" -eq 1 ]] && swapon -a 2>/dev/null || true
    echo "[cleanup] Готово."
}

cmd_run() {
    require_root
    [[ $# -lt 2 ]] && { echo "Использование: sudo $0 run <ID> <PEERS> [BLOCK=2048] [RUN_SEC=300] [--iface IFACE] [--cpu CPU] [--no-aggressive]" >&2; exit 1; }
    local ID="$1" PEERS="$2"; shift 2
    local BLOCK="2048" RUN_SEC="300"
    [[ $# -gt 0 && "$1" =~ ^[0-9]+$ ]] && { BLOCK="$1"; shift; }
    [[ $# -gt 0 && "$1" =~ ^[0-9]+$ ]] && { RUN_SEC="$1"; shift; }

    local IFACE="" CPU="" AGGRESSIVE=1 EXTRA_ARGS=()
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --iface)         IFACE="${2:-}"; shift 2 ;;
            --cpu)           CPU="${2:-}"; shift 2 ;;
            --aggressive)    AGGRESSIVE=1; shift ;;
            --no-aggressive) AGGRESSIVE=0; shift ;;
            *)               EXTRA_ARGS+=("$1"); shift ;;
        esac
    done

    [[ -z "$IFACE" ]] && IFACE="$(detect_eth_iface)"
    [[ -z "$CPU" ]] && CPU="$(detect_run_cpu)"

    ensure_built
    local CSV_FILE="${SCRIPT_DIR}/node${ID}_${BLOCK}b.csv"
    local MAX_ROWS=$(( RUN_SEC * 120000 ))
    [[ "$MAX_ROWS" -lt 15000000 ]] && MAX_ROWS=15000000

    ORIG_RT="$(sysctl -n kernel.sched_rt_runtime_us 2>/dev/null || echo 950000)"
    ORIG_STAT="$(sysctl -n vm.stat_interval 2>/dev/null || echo 1)"
    ORIG_DIRTY_WB="$(sysctl -n vm.dirty_writeback_centisecs 2>/dev/null || echo 500)"
    ORIG_DIRTY_EXP="$(sysctl -n vm.dirty_expire_centisecs 2>/dev/null || echo 3000)"
    ORIG_NUMA="$(sysctl -n kernel.numa_balancing 2>/dev/null || echo "")"
    ORIG_BP="$(sysctl -n net.core.busy_poll 2>/dev/null || echo 0)"
    ORIG_BR="$(sysctl -n net.core.busy_read 2>/dev/null || echo 0)"
    ORIG_GOV="$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null || echo "")"
    ORIG_MIN_F="$(cat /sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_min_freq 2>/dev/null || echo "")"
    ORIG_NO_TURBO="$(cat /sys/devices/system/cpu/intel_pstate/no_turbo 2>/dev/null || echo "")"
    systemctl is-active --quiet irqbalance 2>/dev/null && IRQB_WAS_ACTIVE=1 || IRQB_WAS_ACTIVE=0
    [[ "$(swapon --show --noheadings 2>/dev/null | wc -l)" -gt 0 ]] && HAD_SWAP=1 || HAD_SWAP=0

    CLEANED=0
    trap cleanup EXIT

    [[ "$IRQB_WAS_ACTIVE" -eq 1 ]] && systemctl stop irqbalance 2>/dev/null || true
    SAVED_IRQS=()
    for irq_path in /proc/irq/[0-9]*/smp_affinity_list; do
        [[ -w "$irq_path" ]] || continue
        old_aff="$(cat "$irq_path" 2>/dev/null || echo "")"
        if [[ "$old_aff" != "0" ]]; then
            irq_num="${irq_path#/proc/irq/}"; irq_num="${irq_num%/smp_affinity_list}"
            SAVED_IRQS+=("${irq_num}:${old_aff}")
            echo 0 > "$irq_path" 2>/dev/null || true
        fi
    done
    SAVED_RPS=()
    for rps_file in /sys/class/net/"$IFACE"/queues/rx-*/rps_cpus; do
        [[ -w "$rps_file" ]] || continue
        old_mask="$(cat "$rps_file" 2>/dev/null || echo "")"
        SAVED_RPS+=("${rps_file}:${old_mask}")
        echo 0 > "$rps_file" 2>/dev/null || true
    done
    for d in /sys/devices/system/cpu/cpu[0-9]*/cpufreq; do
        [[ -d "$d" ]] || continue
        [[ -w "$d/scaling_governor" ]] && echo performance > "$d/scaling_governor" 2>/dev/null || true
        maxf="$(cat "$d/cpuinfo_max_freq" 2>/dev/null || true)"
        [[ -n "$maxf" && -w "$d/scaling_min_freq" ]] && echo "$maxf" > "$d/scaling_min_freq" 2>/dev/null || true
    done

    [[ "$HAD_SWAP" -eq 1 ]] && swapoff -a 2>/dev/null || true
    sysctl -q -w net.core.rmem_max=16777216 net.core.wmem_max=16777216 \
                 net.core.busy_poll=50 net.core.busy_read=50 \
                 vm.stat_interval=3600 vm.dirty_writeback_centisecs=60000 vm.dirty_expire_centisecs=60000 2>/dev/null || true
    [[ -n "$ORIG_NUMA" ]] && sysctl -q -w kernel.numa_balancing=0 2>/dev/null || true
    [[ "$(nproc)" -ge 2 ]] && sysctl -q -w kernel.sched_rt_runtime_us=-1 2>/dev/null || true

    ip link set dev "$IFACE" allmulticast on 2>/dev/null || true
    if [[ "$AGGRESSIVE" -eq 1 ]]; then
        [[ -w /sys/devices/system/cpu/intel_pstate/no_turbo ]] && echo 1 > /sys/devices/system/cpu/intel_pstate/no_turbo 2>/dev/null || true
        if command -v ethtool >/dev/null 2>&1; then
            ethtool -C "$IFACE" rx-usecs 0 2>/dev/null || true
            ethtool -C "$IFACE" tx-usecs 0 2>/dev/null || true
            ethtool -C "$IFACE" adaptive-rx off 2>/dev/null || true
            ethtool -C "$IFACE" adaptive-tx off 2>/dev/null || true
            for feat in gro lro tso gso; do
                ethtool -K "$IFACE" "$feat" off 2>/dev/null || true
            done
            ethtool --set-eee "$IFACE" eee off 2>/dev/null || true
        fi
    fi

    "$BIN_FILE" --id "$ID" --peers "$PEERS" --iface "$IFACE" --block "$BLOCK" --run "$RUN_SEC" \
                --cpu "$CPU" --prio 90 --busy-us 50 --no-crc --lock-cstates \
                --max-rows "$MAX_ROWS" --csv "$CSV_FILE" "${EXTRA_ARGS[@]}"
}

case "${1:-}" in
    local)  shift; cmd_local "$@" ;;
    setup)  shift; cmd_setup "$@" ;;
    status) cmd_status ;;
    run)    shift; cmd_run "$@" ;;
    revert) shift; cmd_revert "$@" ;;
    -h|--help|"") usage ;;
    *) echo "Неизвестная команда: ${1:-}" >&2; usage; exit 1 ;;
esac
exit 0
