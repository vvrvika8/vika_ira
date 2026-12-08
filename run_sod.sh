#!/usr/bin/env bash
# ==============================================================================
# run_sod.sh — ВСЁ В ОДНОМ СКРИПТЕ для sod_raw.cpp (T = 250 мкс / 4 кГц):
#   - setup / revert : автонастройка GRUB (isolcpus, nohz_full, rcu_nocbs,
#                      preempt=full, mce, aspm), опц. установка RT-ядра,
#                      поднятие NIC (1000Mb/s Full) и синхронизация config.ini
#   - status         : проверка PREEMPT_RT, GRUB, IRQ, SMI, скорости порта
#   - боевой запуск  : автосборка + RT-разгон + перенос IRQ/RPS + ethtool + откат
#   - local / crash / fuzz : локальный стенд, core+gdb (bt), фаззинг config.ini
#
# Примеры:
#   ./run_sod.sh setup                  # Один раз настроить GRUB + NIC + config.ini
#   ./run_sod.sh setup --install-rt     # То же + попытаться поставить RT/lowlatency ядро
#   ./run_sod.sh setup --cpu 1          # Явно изолировать CPU 1 (авто: 2 при >=3 ядрах)
#   ./run_sod.sh revert                 # Вернуть исходный /etc/default/grub
#   ./run_sod.sh status                 # Проверить готовность узла после reboot
#   ./run_sod.sh 1 3 40000 2048 --config config.ini --csv node1.csv
#   ./run_sod.sh local 3 20000          # Локальный тест 3 узлов на 1 ПК
#   ./run_sod.sh crash                  # Задание 3 (пп. 1-2): core + gdb bt
#   ./run_sod.sh fuzz 15                # Задание 3 (п. 4): фаззинг config.ini
# ==============================================================================
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="${SCRIPT_DIR}/sod_raw.cpp"
BIN="${SCRIPT_DIR}/sod_raw"
BIN_DBG="${SCRIPT_DIR}/sod_raw_debug"
BIN_FUZZ="${SCRIPT_DIR}/sod_config_fuzzer"
GRUB_FILE="${GRUB_FILE:-/etc/default/grub}"
GRUB_BAK="${GRUB_BAK:-/etc/default/grub.sod.bak}"

usage() {
    cat <<'EOF'
Запуск (всё в 1 скрипте, sudo запросится автоматически где нужно):
  ./run_sod.sh setup [--cpu N] [--iface NAME] [--install-rt]
      Разовая настройка сервера: делает резервную копию /etc/default/grub,
      прописывает изоляцию ядра (isolcpus=domain,managed_irq,N, nohz_full=N,
      rcu_nocbs=N, irqaffinity=0, pcie_aspm=off, mce=ignore_ce, preempt=full),
      обновляет GRUB, синхронизирует cpu_affinity в config.ini и поднимает
      Ethernet-порт на 1000Mb/s Full. С флагом --install-rt дополнительно
      пытается установить PREEMPT_RT (Debian) или lowlatency/Ubuntu Pro RT.

  ./run_sod.sh revert
      Откатывает /etc/default/grub из резервной копии и обновляет GRUB.

  ./run_sod.sh status [IFACE]
      Диагностика узла: ядро (PREEMPT_RT / Vanilla), isolated, nohz_full,
      rcu_nocbs, irqbalance, THP, watchdog, SMT-близнецы, NIC и SMI/LOC/NMI.

  ./run_sod.sh <NODE_ID> [EXPECTED_NODES=2] [MAX_CYCLES=40000] [PAYLOAD=2048] [опции...]
      Боевой RT-запуск (4 кГц / 250 мкс): автосборка, C0, SMT off, performance,
      THP=never, watchdog=0, sched_rt_runtime_us=-1, backlog=16384 без busy_poll,
      перенос IRQ/RPS на CPU 0, ethtool и полный автооткат при выходе.

  ./run_sod.sh local [NODES=3] [MAX_CYCLES=20000] [PAYLOAD=2048] [опции...]
      Локальный тест N узлов (2..16) на одном ПК через veth / мост.

  ./run_sod.sh crash [--abort]
      Задание 3 (пп. 1-2): отладочная сборка, ulimit -c unlimited, ./core, gdb bt.

  ./run_sod.sh fuzz [SECONDS=10]
      Задание 3 (п. 4): фаззинг чтения конфигурации (libFuzzer или g++ ASan/UBSan).

Дополнительные опции боевого запуска:
  --config FILE    Загрузить INI-файл (позиционные ID/узлы/CPU имеют приоритет)
  --iface NAME     Явно указать сетевой интерфейс (иначе автовыбор PCIe)
  --ip ADDR        Выбрать интерфейс по IPv4
  --cpu N          Ядро CPU для рабочего потока (по умолчанию isolated или 2)
  --prio N         Приоритет SCHED_FIFO (по умолчанию 50)
  --period US      Период цикла T в мкс (по умолчанию 250 = 4 кГц)
  --timeout US     Максимальное окно приёма в мкс (по умолчанию 200)
  --work-us US     Доп. имитация прикладного расчёта в мкс (по умолчанию 0)
  --warmup N       Число циклов прогрева кэша L1/L2/TLB (по умолчанию 200)
  --chunk B        Размер фрагмента в байтах (64..1470, по умолчанию 1200)
  --mac AA:BB:...  MAC назначения (по умолчанию 03:00:00:00:00:01)
  --no-nic-tune    Пропустить ethtool (для USB-адаптеров)
  --no-irq-tune    Пропустить перенос IRQ/RPS и остановку irqbalance
  --csv FILE       Сохранить декомпозицию каждого цикла в CSV
  --graph          Включить живую гистограмму в терминале
  --poll-rx        Использовать ppoll вместо неблокирующего spin-опроса
EOF
}

if [[ "${1:-}" == "-h" || "${1:-}" == "--help" || $# -eq 0 ]]; then
    usage
    exit 0
fi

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

detect_default_cpu() {
    local iso=""
    [[ -r /sys/devices/system/cpu/isolated ]] && iso="$(tr -d ' \t\n' < /sys/devices/system/cpu/isolated)"
    if [[ -n "$iso" ]]; then
        local exp; exp="$(expand_cpu_list "$iso")"
        echo "${exp%%,*}"
        return 0
    fi
    local cores; cores="$(nproc)"
    if [[ "$cores" -ge 3 ]]; then echo "2"
    elif [[ "$cores" -eq 2 ]]; then echo "1"
    else echo "0"
    fi
}

detect_eth_iface() {
    local dev name state carrier fallback_up="" fallback_pcie=""
    for dev in /sys/class/net/*; do
        [[ -e "$dev" ]] || continue
        name="$(basename "$dev")"
        case "$name" in lo|wl*|ww*|docker*|br-*|br_*|veth*|virbr*|tun*|tap*|wg*|zt*|tailscale*) continue ;; esac
        [[ -d "${dev}/wireless" ]] && continue
        state="$(cat "${dev}/operstate" 2>/dev/null || echo down)"
        carrier="$(cat "${dev}/carrier" 2>/dev/null || echo 0)"
        if [[ "$state" == "up" && "$carrier" == "1" ]]; then
            [[ "$name" != enx* ]] && { echo "$name"; return 0; }
            [[ -z "$fallback_up" ]] && fallback_up="$name"
        elif [[ "$name" != enx* && -z "$fallback_pcie" ]]; then
            fallback_pcie="$name"
        fi
    done
    [[ -n "$fallback_up" ]] && { echo "$fallback_up"; return 0; }
    [[ -n "$fallback_pcie" ]] && { echo "$fallback_pcie"; return 0; }
    return 1
}

is_usb_iface() {
    local ifc="$1"
    [[ "$ifc" == enx* ]] && return 0
    local devpath
    devpath="$(readlink -f "/sys/class/net/${ifc}/device" 2>/dev/null || true)"
    [[ "$devpath" == */usb* ]]
}

update_grub_cmdline() {
    local file="$1" target_cpu="$2"
    local rt_params="isolcpus=domain,managed_irq,${target_cpu} nohz_full=${target_cpu} rcu_nocbs=${target_cpu} irqaffinity=0 intel_idle.max_cstate=0 processor.max_cstate=1 pcie_aspm=off nmi_watchdog=0 nowatchdog nosoftlockup tsc=nowatchdog mce=ignore_ce preempt=full"
    local cur_line cur_val cleaned tok new_val

    if grep -qE '^[[:space:]]*GRUB_CMDLINE_LINUX_DEFAULT=' "$file"; then
        cur_line="$(grep -E '^[[:space:]]*GRUB_CMDLINE_LINUX_DEFAULT=' "$file" | tail -n1)"
        cur_val="${cur_line#*=}"
        cur_val="${cur_val#\"}"
        cur_val="${cur_val%\"}"
        cur_val="${cur_val#\'}"
        cur_val="${cur_val%\'}"

        cleaned=""
        for tok in $cur_val; do
            case "$tok" in
                isolcpus=*|nohz_full=*|rcu_nocbs=*|irqaffinity=*|\
                intel_idle.max_cstate=*|processor.max_cstate=*|\
                pcie_aspm=*|nmi_watchdog=*|nowatchdog|nosoftlockup|\
                tsc=nowatchdog|mce=ignore_ce|preempt=*)
                    continue ;;
                *)
                    cleaned="${cleaned:+${cleaned} }${tok}" ;;
            esac
        done
        new_val="${cleaned:+${cleaned} }${rt_params}"
        awk -v nv="$new_val" '
            BEGIN { replaced=0 }
            /^[[:space:]]*GRUB_CMDLINE_LINUX_DEFAULT=/ && !replaced {
                print "GRUB_CMDLINE_LINUX_DEFAULT=\"" nv "\""
                replaced=1
                next
            }
            { print }
        ' "$file" > "${file}.tmp" && mv -f "${file}.tmp" "$file"
    else
        echo "GRUB_CMDLINE_LINUX_DEFAULT=\"${rt_params}\"" >> "$file"
    fi
}

check_rt_environment() {
    local target_cpu="$1" target_if="${2:-}"
    local kver ktype iso nohz cmdline irqb_st
    kver="$(uname -rv)"
    if [[ "$kver" == *PREEMPT_RT* || -f /sys/kernel/realtime ]]; then
        ktype="PREEMPT_RT (OK)"
    elif [[ "$kver" == *PREEMPT_DYNAMIC* ]] && grep -q "preempt=full" /proc/cmdline 2>/dev/null; then
        ktype="PREEMPT_DYNAMIC + preempt=full (OK для цикла 250 мкс)"
    else
        ktype="Vanilla / не-RT (для сжатия хвостов запустите: ./run_sod.sh setup [--install-rt])"
    fi
    iso="$(tr -d ' \t\n' < /sys/devices/system/cpu/isolated 2>/dev/null || true)"
    nohz="$(tr -d ' \t\n' < /sys/devices/system/cpu/nohz_full 2>/dev/null || true)"
    cmdline="$(cat /proc/cmdline 2>/dev/null || true)"
    irqb_st="$(systemctl is-active irqbalance 2>/dev/null || echo 'не установлен/inactive')"

    echo "=== Диагностика RT-окружения ==="
    echo "  Ядро:         ${kver}"
    echo "  Режим RT:     ${ktype}"
    echo "  Целевой CPU:  CPU${target_cpu} (isolated='${iso:-нет}', nohz_full='${nohz:-нет}')"
    if [[ -r "/sys/devices/system/cpu/cpu${target_cpu}/topology/thread_siblings_list" ]]; then
        echo "  SMT-близнецы: $(cat "/sys/devices/system/cpu/cpu${target_cpu}/topology/thread_siblings_list")"
    fi
    echo "  GRUB-параметры:"
    for tok in isolcpus nohz_full rcu_nocbs irqaffinity pcie_aspm mce tsc preempt; do
        if [[ "$cmdline" == *"${tok}="* ]]; then
            printf "    [OK] %s\n" "$(grep -oE "${tok}=[^ ]+" <<< "$cmdline" | head -n1)"
        else
            printf "    [--] %s не задан в GRUB\n" "$tok"
        fi
    done
    echo "  irqbalance:   ${irqb_st}"
    if [[ -r /sys/kernel/mm/transparent_hugepage/enabled ]]; then
        echo "  THP enabled:  $(cat /sys/kernel/mm/transparent_hugepage/enabled)"
        echo "  THP defrag:   $(cat /sys/kernel/mm/transparent_hugepage/defrag 2>/dev/null || echo 'n/a')"
    fi
    echo "  Watchdog:     nmi=$(sysctl -n kernel.nmi_watchdog 2>/dev/null || echo n/a), soft=$(sysctl -n kernel.watchdog 2>/dev/null || echo n/a)"
    echo "  RT-квота:     sched_rt_runtime_us=$(sysctl -n kernel.sched_rt_runtime_us 2>/dev/null || echo n/a)"
    echo "  Backlog:      netdev_max_backlog=$(sysctl -n net.core.netdev_max_backlog 2>/dev/null || echo n/a)"
    if [[ -n "$target_if" ]]; then
        echo "  Интерфейс:    ${target_if} ($(is_usb_iface "$target_if" && echo 'USB — квант 125 мкс!' || echo 'PCIe/встроенный'))"
        if command -v ethtool >/dev/null 2>&1; then
            ethtool "$target_if" 2>/dev/null | grep -E "Speed:|Duplex:|Link detected:" | sed 's/^/    /' || true
        fi
    fi
    if [[ -r /proc/interrupts ]]; then
        echo "  Счётчики /proc/interrupts (SMI / NMI / LOC):"
        grep -E "^[[:space:]]*(CPU0|SMI:|NMI:|LOC:)" /proc/interrupts | head -n 5 | sed 's/^/    /' || true
    fi
}

# ==============================================================================
# Режим диагностики: ./run_sod.sh status [IFACE] (sudo не обязателен)
# ==============================================================================
if [[ "$1" == "status" ]]; then
    shift
    ST_IF="${1:-$(detect_eth_iface || true)}"
    ST_CPU="$(detect_default_cpu)"
    check_rt_environment "$ST_CPU" "$ST_IF"
    exit 0
fi

# ==============================================================================
# Задание 3 (п. 4): Фаззинг функции чтения конфигурации (sudo не требуется)
# ==============================================================================
if [[ "$1" == "fuzz" ]]; then
    shift
    FUZZ_SEC="${1:-10}"
    if [[ ! -f "$SRC" ]]; then
        echo "Ошибка: рядом со скриптом не найден файл '$SRC'." >&2
        exit 1
    fi
    if ! [[ "$FUZZ_SEC" =~ ^[0-9]+$ ]] || [[ "$FUZZ_SEC" -lt 1 ]]; then
        echo "Ошибка: укажите длительность фаззинга в секундах (например: ./run_sod.sh fuzz 15)." >&2
        exit 1
    fi

    CORPUS_DIR="${SCRIPT_DIR}/fuzz_corpus"
    mkdir -p "$CORPUS_DIR"
    if [[ -f "${SCRIPT_DIR}/config.ini" ]]; then
        cp -f "${SCRIPT_DIR}/config.ini" "${CORPUS_DIR}/seed_default.ini"
    else
        cat > "${CORPUS_DIR}/seed_default.ini" <<'EOF'
node_id = 1
expected_nodes = 3
interface_name = auto
dest_mac = 03:00:00:00:00:01
data_ethertype = 0x88B5
discovery_ethertype = 0x88B6
payload_size_bytes = 2048
chunk_payload_bytes = 1200
cycle_period_us = 250
max_cycles = 40000
receive_timeout_us = 200
EOF
    fi
    printf 'node_id = -1\npayload_size_bytes = 999999999999\ndest_mac = zz:zz:zz:zz:zz:zz\n' > "${CORPUS_DIR}/seed_bad.ini"

    if command -v clang++ >/dev/null 2>&1; then
        echo "[FUZZ] Попытка сборки libFuzzer (clang++ -fsanitize=fuzzer,address,undefined)..."
        if clang++ -std=c++17 -g -O1 -DFUZZ_CONFIG -fsanitize=fuzzer,address,undefined \
            -Wall -Wextra -Wpedantic -o "$BIN_FUZZ" "$SRC" -pthread 2>/dev/null; then
            echo "[FUZZ] Запуск libFuzzer на ${FUZZ_SEC} с (корпус: ${CORPUS_DIR})..."
            "$BIN_FUZZ" -max_total_time="$FUZZ_SEC" -max_len=4096 "$CORPUS_DIR"
            exit $?
        fi
        echo "[FUZZ] clang++ без runtime libFuzzer — переключаюсь на автономный фаззер g++."
    fi

    echo "[FUZZ] Компиляция автономного фаззера (g++ -DFUZZ_CONFIG_STANDALONE -fsanitize=address,undefined)..."
    if ! g++ -std=c++17 -g -O1 -DFUZZ_CONFIG_STANDALONE -fsanitize=address,undefined \
        -Wall -Wextra -Wpedantic -o "$BIN_FUZZ" "$SRC" -pthread 2>/dev/null; then
        echo "[FUZZ] libasan недоступен — сборка без ASan..."
        g++ -std=c++17 -g -O1 -DFUZZ_CONFIG_STANDALONE \
            -Wall -Wextra -Wpedantic -o "$BIN_FUZZ" "$SRC" -pthread || exit 1
    fi
    echo "[FUZZ] Запуск фаззинга load_config_file / parse_config_buffer на ${FUZZ_SEC} с..."
    "$BIN_FUZZ" "$FUZZ_SEC"
    exit $?
fi

# ==============================================================================
# Задание 3 (пп. 1-2): Краш + генерация файла core + разбор в gdb (bt)
# ==============================================================================
if [[ "$1" == "crash" ]]; then
    shift
    CRASH_FLAG="--crash"
    [[ "${1:-}" == "--abort" ]] && CRASH_FLAG="--crash-abort"

    if [[ ! -f "$SRC" ]]; then
        echo "Ошибка: рядом со скриптом не найден файл '$SRC'." >&2
        exit 1
    fi

    echo "[CRASH] Компиляция отладочной сборки (-g -O0 -fno-omit-frame-pointer)..."
    g++ -std=c++17 -g -O0 -fno-omit-frame-pointer \
        -Wall -Wextra -Wpedantic -o "$BIN_DBG" "$SRC" -pthread || exit 1

    ORIG_CORE_PAT=""
    CHANGED_CORE_PAT=0
    restore_core_pat() {
        if [[ $CHANGED_CORE_PAT -eq 1 && -n "$ORIG_CORE_PAT" ]]; then
            sudo sysctl -w "kernel.core_pattern=${ORIG_CORE_PAT}" >/dev/null 2>&1 || true
            echo "[RESTORE] kernel.core_pattern восстановлен."
        fi
    }
    trap restore_core_pat EXIT INT TERM

    if [[ -r /proc/sys/kernel/core_pattern ]]; then
        ORIG_CORE_PAT="$(cat /proc/sys/kernel/core_pattern)"
        if [[ "$ORIG_CORE_PAT" == \|* ]]; then
            echo "[CRASH] Обнаружен системный перехватчик core_pattern: ${ORIG_CORE_PAT}"
            echo "[CRASH] Временно переключаю kernel.core_pattern=core (понадобится sudo)..."
            if sudo sysctl -w kernel.core_pattern=core >/dev/null 2>&1; then
                CHANGED_CORE_PAT=1
            else
                echo "[WARN] Не удалось сменить core_pattern; если ./core не появится, используйте coredumpctl gdb." >&2
            fi
        fi
    fi

    rm -f "${SCRIPT_DIR}/core" "${SCRIPT_DIR}"/core.*
    echo "[CRASH] Запуск с ulimit -c unlimited (${BIN_DBG} ${CRASH_FLAG})..."
    (
        cd "$SCRIPT_DIR" || exit 1
        ulimit -c unlimited
        "$BIN_DBG" "$CRASH_FLAG"
    )
    CRASH_RC=$?
    echo "[CRASH] Программа завершилась аварийно с кодом ${CRASH_RC}."

    CORE_FILE=""
    if [[ -f "${SCRIPT_DIR}/core" ]]; then
        CORE_FILE="${SCRIPT_DIR}/core"
    else
        shopt -s nullglob
        cand=("${SCRIPT_DIR}"/core.*)
        shopt -u nullglob
        if [[ ${#cand[@]} -gt 0 ]]; then
            mv -f "${cand[0]}" "${SCRIPT_DIR}/core"
            CORE_FILE="${SCRIPT_DIR}/core"
        fi
    fi

    if [[ -n "$CORE_FILE" ]]; then
        echo "[CRASH] Файл core сформирован: ${CORE_FILE} ($(du -h "$CORE_FILE" | awk '{print $1}'))"
        echo "[CRASH] Ручной просмотр в gdb: gdb ./sod_raw_debug -c core  ->  bt"
        if command -v gdb >/dev/null 2>&1; then
            echo
            echo "=== Автоматический вывод gdb (bt) ==="
            gdb -batch -ex "bt" -ex "frame 0" "$BIN_DBG" "$CORE_FILE"
        else
            echo "[INFO] gdb не установлен. Установите: sudo apt install gdb"
        fi
    else
        echo "[WARN] Файл ./core не найден. Проверьте ulimit -c и /proc/sys/kernel/core_pattern." >&2
    fi
    exit 0
fi

# Все остальные режимы (setup, revert, local, боевой RT-запуск) требуют root
if [[ ${EUID:-$(id -u)} -ne 0 ]]; then
    exec sudo bash "$0" "$@"
fi

# ==============================================================================
# Разовая настройка сервера: ./run_sod.sh setup [--cpu N] [--iface NAME] [--install-rt]
# ==============================================================================
if [[ "$1" == "setup" ]]; then
    shift
    SETUP_CPU=""
    SETUP_IFACE=""
    INSTALL_RT=0
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --cpu)        SETUP_CPU="${2:-}"; shift 2 ;;
            --iface)      SETUP_IFACE="${2:-}"; shift 2 ;;
            --install-rt) INSTALL_RT=1; shift ;;
            *)            echo "Неизвестный флаг setup: $1" >&2; exit 1 ;;
        esac
    done

    CORES="$(nproc)"
    if [[ -z "$SETUP_CPU" ]]; then
        if [[ "$CORES" -ge 3 ]]; then SETUP_CPU="2"
        elif [[ "$CORES" -eq 2 ]]; then SETUP_CPU="1"
        else
            echo "Ошибка: на машине всего 1 ядро CPU, изолировать отдельное ядро нельзя." >&2
            exit 1
        fi
    fi
    if ! [[ "$SETUP_CPU" =~ ^[0-9]+$ ]] || [[ "$SETUP_CPU" -lt 1 || "$SETUP_CPU" -ge "$CORES" ]]; then
        echo "Ошибка: --cpu должен быть от 1 до $((CORES - 1)) (CPU 0 остаётся под ОС и IRQ)." >&2
        exit 1
    fi

    # 1. Настройка GRUB (с резервной копией для revert)
    if [[ ! -f "$GRUB_FILE" ]]; then
        echo "Ошибка: не найден файл '$GRUB_FILE'." >&2
        exit 1
    fi
    if [[ ! -f "$GRUB_BAK" ]]; then
        cp -p "$GRUB_FILE" "$GRUB_BAK"
        echo "[SETUP] Сохранена резервная копия: ${GRUB_BAK}"
    fi
    update_grub_cmdline "$GRUB_FILE" "$SETUP_CPU"
    echo "[SETUP] Обновлена строка GRUB для изоляции CPU${SETUP_CPU}:"
    grep -E '^[[:space:]]*GRUB_CMDLINE_LINUX_DEFAULT=' "$GRUB_FILE" | sed 's/^/  /'

    # 2. Опциональная установка RT / lowlatency ядра (если передан --install-rt)
    if [[ $INSTALL_RT -eq 1 ]]; then
        OS_ID=""
        [[ -r /etc/os-release ]] && OS_ID="$(. /etc/os-release && echo "${ID:-}")"
        if [[ "$(uname -rv)" == *PREEMPT_RT* || -f /sys/kernel/realtime ]]; then
            echo "[SETUP] Ядро PREEMPT_RT уже установлено и активно."
        elif [[ "$OS_ID" == "debian" ]]; then
            echo "[SETUP] Установка linux-image-rt-amd64 (Debian)..."
            apt-get update && apt-get install -y linux-image-rt-amd64 || \
                echo "[WARN] Не удалось установить RT-ядро (нет интернета?). Остаётся preempt=full в GRUB." >&2
        elif [[ "$OS_ID" == "ubuntu" ]]; then
            if command -v pro >/dev/null 2>&1 && pro status 2>/dev/null | grep -qi "attached"; then
                echo "[SETUP] Включение Ubuntu Pro realtime-kernel..."
                pro enable realtime-kernel --assume-yes || \
                    echo "[WARN] Не удалось включить realtime-kernel; проверьте 'pro status'." >&2
            else
                echo "[SETUP] Ubuntu Pro не привязан — пробую поставить linux-lowlatency (с preempt=full)..."
                apt-get update && apt-get install -y linux-lowlatency || \
                    echo "[WARN] Установка не удалась (нет интернета?). Для PREEMPT_RT на Ubuntu нужен 'sudo pro attach <TOKEN> && sudo pro enable realtime-kernel'." >&2
            fi
        else
            echo "[INFO] Дистрибутив '${OS_ID:-unknown}': для PREEMPT_RT установите RT-ядро штатным пакетным менеджером; в GRUB уже прописан preempt=full."
        fi
    else
        echo "[SETUP] В GRUB добавлен preempt=full (для установки пакета RT-ядра позже: ./run_sod.sh setup --install-rt)."
    fi

    # 3. Обновление загрузчика GRUB
    if command -v update-grub >/dev/null 2>&1; then
        update-grub
    elif command -v grub-mkconfig >/dev/null 2>&1; then
        grub-mkconfig -o /boot/grub/grub.cfg
    else
        echo "[WARN] Команда update-grub не найдена — обновите конфиг GRUB вручную." >&2
    fi

    # 4. Синхронизация cpu_affinity в config.ini рядом со скриптом
    if [[ -f "${SCRIPT_DIR}/config.ini" ]]; then
        if grep -qE '^[[:space:]]*cpu_affinity[[:space:]]*=' "${SCRIPT_DIR}/config.ini"; then
            sed -i -E "s/^[[:space:]]*cpu_affinity[[:space:]]*=.*/cpu_affinity = ${SETUP_CPU}/" "${SCRIPT_DIR}/config.ini"
            echo "[SETUP] В ${SCRIPT_DIR}/config.ini выставлено cpu_affinity = ${SETUP_CPU}."
        fi
    fi

    # 5. Поднятие и проверка сетевого интерфейса (1000Mb/s Full, Link detected: yes)
    [[ -z "$SETUP_IFACE" ]] && SETUP_IFACE="$(detect_eth_iface || true)"
    if [[ -n "$SETUP_IFACE" ]]; then
        echo "[SETUP] Проверка сетевого порта ${SETUP_IFACE}..."
        ip link set dev "$SETUP_IFACE" up allmulticast on 2>/dev/null || true
        if command -v ethtool >/dev/null 2>&1; then
            cur_spd="$(ethtool "$SETUP_IFACE" 2>/dev/null | awk -F': ' '/Speed:/{print $2}')"
            cur_lnk="$(ethtool "$SETUP_IFACE" 2>/dev/null | awk -F': ' '/Link detected:/{print $2}')"
            if [[ "$cur_lnk" != "yes" || "$cur_spd" != "1000Mb/s" ]]; then
                echo "[SETUP] Перезапуск автосогласования на ${SETUP_IFACE}..."
                ethtool -s "$SETUP_IFACE" autoneg on >/dev/null 2>&1 || true
                ethtool -r "$SETUP_IFACE" >/dev/null 2>&1 || true
                sleep 2
            fi
            ethtool "$SETUP_IFACE" 2>/dev/null | grep -E "Speed:|Duplex:|Link detected:" | sed 's/^/  /' || true
        fi
    else
        echo "[WARN] Проводной интерфейс не найден (проверьте 'ip -br link')." >&2
    fi

    echo
    echo "[SETUP] Готово! Перезагрузите сервер командой: sudo reboot"
    echo "        После перезагрузки проверьте: ./run_sod.sh status"
    exit 0
fi

# ==============================================================================
# Откат GRUB в исходное состояние: ./run_sod.sh revert
# ==============================================================================
if [[ "$1" == "revert" ]]; then
    if [[ -f "$GRUB_BAK" ]]; then
        cp -p "$GRUB_BAK" "$GRUB_FILE"
        echo "[REVERT] Файл ${GRUB_FILE} восстановлен из ${GRUB_BAK}."
        if command -v update-grub >/dev/null 2>&1; then
            update-grub
        elif command -v grub-mkconfig >/dev/null 2>&1; then
            grub-mkconfig -o /boot/grub/grub.cfg
        fi
        echo "[REVERT] Готово. Выполните 'sudo reboot' для применения."
    else
        echo "Резервная копия ${GRUB_BAK} не найдена — откат не требуется." >&2
        exit 1
    fi
    exit 0
fi

ensure_built() {
    if [[ ! -f "$SRC" ]]; then
        echo "Ошибка: рядом со скриптом не найден файл '$SRC'." >&2
        exit 1
    fi
    if [[ ! -x "$BIN" || "$SRC" -nt "$BIN" ]]; then
        echo "[BUILD] Компиляция sod_raw.cpp (-O3 -g -march=native -mtune=native -flto)..."
        g++ -std=c++17 -O3 -g -march=native -mtune=native -flto -DNDEBUG \
            -Wall -Wextra -Wpedantic -o "$BIN" "$SRC" -pthread || exit 1
    fi
}

# ==============================================================================
# Локальный режим на одном ПК: ./run_sod.sh local [NODES=3] [CYCLES=20000] [PAYLOAD=2048]
# ==============================================================================
if [[ "$1" == "local" ]]; then
    shift
    NODES="${1:-3}"
    CYCLES="${2:-20000}"
    PAYLOAD="${3:-2048}"
    EXTRA_LOCAL=()
    [[ $# -ge 4 ]] && { shift 3; EXTRA_LOCAL=("$@"); }

    if ! [[ "$NODES" =~ ^[0-9]+$ ]] || [[ "$NODES" -lt 2 || "$NODES" -gt 16 ]]; then
        echo "Ошибка: для local нужно от 2 до 16 узлов." >&2
        exit 1
    fi
    ensure_built

    LOCAL_PIDS=()
    LOCAL_DONE=0
    cleanup_local() {
        [[ $LOCAL_DONE -eq 1 ]] && return
        LOCAL_DONE=1
        set +e
        for p in "${LOCAL_PIDS[@]}"; do kill -INT "$p" 2>/dev/null; done
        wait 2>/dev/null
        for ((i = 1; i <= NODES; i++)); do ip link del "sod_h${i}" 2>/dev/null; done
        ip link del br_sod 2>/dev/null
        echo "[LOCAL] Виртуальные интерфейсы удалены."
    }
    trap cleanup_local EXIT INT TERM

    CORES="$(nproc)"
    if [[ "$NODES" -eq 2 ]]; then
        echo "[LOCAL] Прямая veth-пара (2 узла, циклов=${CYCLES}, T=250 мкс, блок=${PAYLOAD} Б)..."
        ip link del sod_h1 2>/dev/null || true
        ip link add sod_h1 type veth peer name sod_n1
        ip link set sod_h1 up allmulticast on
        ip link set sod_n1 up allmulticast on

        c2=$(( CORES > 2 ? 2 : 1 ))
        c1=$(( CORES > 4 ? 4 : (CORES > 1 ? 1 : 0) ))
        "$BIN" --id 2 --nodes 2 --cycles "$CYCLES" --payload "$PAYLOAD" --iface sod_h1 \
               --cpu "$c2" --prio 0 --no-qdisc-bypass --no-mlock \
               ${EXTRA_LOCAL[@]+"${EXTRA_LOCAL[@]}"} >/dev/null 2>&1 &
        LOCAL_PIDS+=($!)

        "$BIN" --id 1 --nodes 2 --cycles "$CYCLES" --payload "$PAYLOAD" --iface sod_n1 \
               --cpu "$c1" --prio 0 --no-qdisc-bypass --no-mlock \
               ${EXTRA_LOCAL[@]+"${EXTRA_LOCAL[@]}"}
    else
        echo "[LOCAL] Мост br_sod без STP/snooping (${NODES} узлов, циклов=${CYCLES}, T=250 мкс, блок=${PAYLOAD} Б)..."
        ip link del br_sod 2>/dev/null || true
        ip link add br_sod type bridge stp_state 0 forward_delay 0 ageing_time 0 mcast_snooping 0
        ip link set br_sod txqueuelen 10000 up
        sysctl -q -w net.bridge.bridge-nf-call-iptables=0 net.bridge.bridge-nf-call-ip6tables=0 2>/dev/null || true

        for ((i = 1; i <= NODES; i++)); do
            ip link del "sod_h${i}" 2>/dev/null || true
            ip link add "sod_h${i}" type veth peer name "sod_n${i}"
            ip link set "sod_h${i}" master br_sod up
            ip link set "sod_n${i}" up allmulticast on
        done

        for ((i = 2; i <= NODES; i++)); do
            cpu_i=$(( (i * 2) % CORES ))
            "$BIN" --id "$i" --nodes "$NODES" --cycles "$CYCLES" --payload "$PAYLOAD" --iface "sod_n${i}" \
                   --cpu "$cpu_i" --prio 0 --no-qdisc-bypass --no-mlock \
                   ${EXTRA_LOCAL[@]+"${EXTRA_LOCAL[@]}"} >/dev/null 2>&1 &
            LOCAL_PIDS+=($!)
        done

        c1=$(( CORES > 2 ? 2 : 0 ))
        "$BIN" --id 1 --nodes "$NODES" --cycles "$CYCLES" --payload "$PAYLOAD" --iface sod_n1 \
               --cpu "$c1" --prio 0 --no-qdisc-bypass --no-mlock \
               ${EXTRA_LOCAL[@]+"${EXTRA_LOCAL[@]}"}
    fi
    exit $?
fi

# ==============================================================================
# Боевой RT-запуск на физическом узле (разгон ПК + увод IRQ/RPS + NIC + откат)
# ==============================================================================
NODE_ID="$1"; shift
EXPECTED_NODES="2"
MAX_CYCLES="40000"
PAYLOAD="2048"

[[ $# -gt 0 && "$1" =~ ^[0-9]+$ ]] && { EXPECTED_NODES="$1"; shift; }
[[ $# -gt 0 && "$1" =~ ^[0-9]+$ ]] && { MAX_CYCLES="$1"; shift; }
[[ $# -gt 0 && "$1" =~ ^[0-9]+$ ]] && { PAYLOAD="$1"; shift; }

CFG_CPU=""
CFG_IFACE=""
CFG_IP=""
CFG_FILE=""
DO_NIC_TUNE=1
DO_IRQ_TUNE=1
EXTRA_ARGS=()

while [[ $# -gt 0 ]]; do
    case "$1" in
        --config)      CFG_FILE="${2:-}"; shift 2 ;;
        --cpu)         CFG_CPU="${2:-}"; shift 2 ;;
        --iface)       CFG_IFACE="${2:-}"; shift 2 ;;
        --ip)          CFG_IP="${2:-}"; EXTRA_ARGS+=("--ip" "$CFG_IP"); shift 2 ;;
        --no-nic-tune) DO_NIC_TUNE=0; shift ;;
        --no-irq-tune) DO_IRQ_TUNE=0; shift ;;
        *)             EXTRA_ARGS+=("$1"); shift ;;
    esac
done

[[ -z "$CFG_CPU" ]] && CFG_CPU="$(detect_default_cpu)"
if [[ -z "$CFG_IFACE" && -z "$CFG_IP" ]]; then
    CFG_IFACE="$(detect_eth_iface || true)"
    if [[ -z "$CFG_IFACE" ]]; then
        echo "Ошибка: не найден активный проводной интерфейс. Укажите --iface <NAME>, --ip <ADDR> или ./run_sod.sh local 3" >&2
        ip -br link >&2
        exit 1
    fi
fi

ensure_built

# Проверка PREEMPT_RT и GRUB-изоляции перед стартом
KVER="$(uname -rv)"
ISO_NOW="$(tr -d ' \t\n' < /sys/devices/system/cpu/isolated 2>/dev/null || true)"
NOHZ_NOW="$(tr -d ' \t\n' < /sys/devices/system/cpu/nohz_full 2>/dev/null || true)"
if [[ "$KVER" == *PREEMPT_RT* || -f /sys/kernel/realtime ]]; then
    echo "[RT-CHECK] Ядро: PREEMPT_RT | CPU=${CFG_CPU} | isolated='${ISO_NOW:-нет}' | nohz_full='${NOHZ_NOW:-нет}'"
elif grep -q "preempt=full" /proc/cmdline 2>/dev/null; then
    echo "[RT-CHECK] Ядро: preempt=full | CPU=${CFG_CPU} | isolated='${ISO_NOW:-нет}' | nohz_full='${NOHZ_NOW:-нет}'"
else
    echo "[RT-CHECK] ВНИМАНИЕ: ядро Vanilla (для настройки выполните: ./run_sod.sh setup) | CPU=${CFG_CPU} | isolated='${ISO_NOW:-нет}'"
fi

declare -A ORIG_GOVERNOR
declare -A ORIG_SYSCTL
declare -A ORIG_IRQ_AFFINITY
declare -A ORIG_RPS_CPUS
OFFLINED_SIBLINGS=()
ORIG_THP_ENABLED=""
ORIG_THP_DEFRAG=""
RESTORE_IRQBALANCE=0
CLEANED_UP=0

cleanup() {
    if [[ $CLEANED_UP -eq 1 ]]; then
        return
    fi
    CLEANED_UP=1
    set +e

    exec 3>&- 2>/dev/null

    for sib in "${OFFLINED_SIBLINGS[@]}"; do
        echo 1 > "/sys/devices/system/cpu/cpu${sib}/online" 2>/dev/null
    done

    for gov_file in "${!ORIG_GOVERNOR[@]}"; do
        echo "${ORIG_GOVERNOR[$gov_file]}" > "$gov_file" 2>/dev/null
    done

    if [[ -n "$ORIG_THP_ENABLED" && -w /sys/kernel/mm/transparent_hugepage/enabled ]]; then
        echo "$ORIG_THP_ENABLED" > /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null
    fi
    if [[ -n "$ORIG_THP_DEFRAG" && -w /sys/kernel/mm/transparent_hugepage/defrag ]]; then
        echo "$ORIG_THP_DEFRAG" > /sys/kernel/mm/transparent_hugepage/defrag 2>/dev/null
    fi

    for key in "${!ORIG_SYSCTL[@]}"; do
        sysctl -w "${key}=${ORIG_SYSCTL[$key]}" >/dev/null 2>&1
    done

    for irq_f in "${!ORIG_IRQ_AFFINITY[@]}"; do
        echo "${ORIG_IRQ_AFFINITY[$irq_f]}" > "$irq_f" 2>/dev/null
    done
    for rps_f in "${!ORIG_RPS_CPUS[@]}"; do
        echo "${ORIG_RPS_CPUS[$rps_f]}" > "$rps_f" 2>/dev/null
    done
    if [[ $RESTORE_IRQBALANCE -eq 1 ]]; then
        systemctl start irqbalance >/dev/null 2>&1
    fi

    echo "[RESTORE] Все параметры ядра, SMT, IRQ/RPS и энергосбережения возвращены в исходное состояние."
}

trap cleanup EXIT INT TERM

# 1. Блокируем глубокие C-states (держим CPU в C0)
if [[ -w /dev/cpu_dma_latency ]]; then
    exec 3>/dev/cpu_dma_latency
    printf '\x00\x00\x00\x00' >&3
fi

# 2. Отключаем SMT-близнеца (Hyper-Threading) для целевого ядра (кэш L1/L2 и TLB)
SIB_FILE="/sys/devices/system/cpu/cpu${CFG_CPU}/topology/thread_siblings_list"
if [[ "$CFG_CPU" -ge 0 && -f "$SIB_FILE" ]]; then
    SIBLINGS="$(expand_cpu_list "$(cat "$SIB_FILE")")"
    IFS=',' read -ra SIB_ARR <<< "$SIBLINGS"
    for sib in "${SIB_ARR[@]}"; do
        if [[ "$sib" != "$CFG_CPU" && "$sib" != "0" && -w "/sys/devices/system/cpu/cpu${sib}/online" ]]; then
            if [[ "$(cat "/sys/devices/system/cpu/cpu${sib}/online" 2>/dev/null)" == "1" ]]; then
                echo 0 > "/sys/devices/system/cpu/cpu${sib}/online" 2>/dev/null && OFFLINED_SIBLINGS+=("$sib")
            fi
        fi
    done
fi

# 3. Максимальная частота CPU (governor = performance)
for gov_file in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do
    if [[ -f "$gov_file" ]]; then
        ORIG_GOVERNOR["$gov_file"]="$(cat "$gov_file")"
        echo "performance" > "$gov_file" 2>/dev/null || true
    fi
done

# 4. Отключаем Transparent Huge Pages (защита от пауз khugepaged 200-300 мкс)
if [[ -w /sys/kernel/mm/transparent_hugepage/enabled ]]; then
    ORIG_THP_ENABLED="$(awk '{for(i=1;i<=NF;i++) if($i ~ /^\[.*\]$/) {gsub(/[\[\]]/,"",$i); print $i}}' /sys/kernel/mm/transparent_hugepage/enabled)"
    echo never > /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null || true
fi
if [[ -w /sys/kernel/mm/transparent_hugepage/defrag ]]; then
    ORIG_THP_DEFRAG="$(awk '{for(i=1;i<=NF;i++) if($i ~ /^\[.*\]$/) {gsub(/[\[\]]/,"",$i); print $i}}' /sys/kernel/mm/transparent_hugepage/defrag)"
    echo never > /sys/kernel/mm/transparent_hugepage/defrag 2>/dev/null || true
fi

# 5. Настройка ядра (отказ от 5%-й RT-квоты, watchdog=0, backlog=16384, без busy_poll)
SYSCTL_TARGETS=(
    "kernel.sched_rt_runtime_us=-1"
    "kernel.nmi_watchdog=0"
    "kernel.watchdog=0"
    "kernel.numa_balancing=0"
    "vm.stat_interval=60"
    "net.core.rmem_max=16777216"
    "net.core.wmem_max=16777216"
    "net.core.netdev_max_backlog=16384"
)

for entry in "${SYSCTL_TARGETS[@]}"; do
    key="${entry%%=*}"
    val="${entry#*=}"
    if cur="$(sysctl -n "$key" 2>/dev/null)"; then
        ORIG_SYSCTL["$key"]="$cur"
        sysctl -w "${key}=${val}" >/dev/null 2>&1 || true
    fi
done

# 6. Перенос аппаратных прерываний (IRQ) и сетевых очередей (RPS) на CPU 0
if [[ $DO_IRQ_TUNE -eq 1 && "$CFG_CPU" -gt 0 ]]; then
    if command -v systemctl >/dev/null 2>&1 && systemctl is-active --quiet irqbalance 2>/dev/null; then
        systemctl stop irqbalance >/dev/null 2>&1 && RESTORE_IRQBALANCE=1
    fi
    for irq_f in /proc/irq/[0-9]*/smp_affinity_list; do
        [[ -w "$irq_f" ]] || continue
        cur_aff="$(cat "$irq_f" 2>/dev/null || true)"
        if [[ -n "$cur_aff" && "$cur_aff" != "0" ]]; then
            if echo 0 > "$irq_f" 2>/dev/null; then
                ORIG_IRQ_AFFINITY["$irq_f"]="$cur_aff"
            fi
        fi
    done
    if [[ -n "$CFG_IFACE" ]]; then
        for rps_f in "/sys/class/net/${CFG_IFACE}"/queues/rx-*/rps_cpus; do
            [[ -w "$rps_f" ]] || continue
            cur_rps="$(cat "$rps_f" 2>/dev/null || true)"
            if [[ -n "$cur_rps" ]]; then
                ORIG_RPS_CPUS["$rps_f"]="$cur_rps"
                echo 1 > "$rps_f" 2>/dev/null || true
            fi
        done
    fi
fi

# 7. Поднятие порта и минимизация задержек NIC (раздельные вызовы ethtool -C/-K/-A)
if [[ -n "$CFG_IFACE" ]]; then
    ip link set dev "$CFG_IFACE" up allmulticast on 2>/dev/null || true
    if [[ $DO_NIC_TUNE -eq 1 ]] && command -v ethtool >/dev/null 2>&1; then
        # Применяем каждый параметр раздельно: драйверы Intel (e1000e/igb) не поддерживают
        # rx-frames/tx-frames и отклоняют всю команду целиком, оставляя rx-usecs=3 (dynamic ITR).
        for coal_opt in "adaptive-rx off" "adaptive-tx off" "rx-usecs 0" "tx-usecs 0" "rx-frames 1" "tx-frames 1"; do
            # shellcheck disable=SC2086
            ethtool -C "$CFG_IFACE" $coal_opt >/dev/null 2>&1 || true
        done
        for feat in gro lro tso gso; do
            ethtool -K "$CFG_IFACE" "$feat" off >/dev/null 2>&1 || true
        done
        for pause_opt in "rx off" "tx off"; do
            # shellcheck disable=SC2086
            ethtool -A "$CFG_IFACE" $pause_opt >/dev/null 2>&1 || true
        done
        if ! is_usb_iface "$CFG_IFACE"; then
            ethtool --set-eee "$CFG_IFACE" eee off >/dev/null 2>&1 || true
        fi
        RX_U="$(ethtool -c "$CFG_IFACE" 2>/dev/null | awk '/^rx-usecs:/{print $2}')"
        TX_U="$(ethtool -c "$CFG_IFACE" 2>/dev/null | awk '/^tx-usecs:/{print $2}')"
        echo "[NIC] ${CFG_IFACE}: rx-usecs=${RX_U:-n/a}, tx-usecs=${TX_U:-n/a}"
    fi
fi

# 8. Старт процесса на CPU 0 (--config идёт ПЕРВЫМ, чтобы не перетереть --cpu и ID!)
CMD=("$BIN")
[[ -n "$CFG_FILE" ]] && CMD+=(--config "$CFG_FILE")
CMD+=(
    --id "$NODE_ID"
    --nodes "$EXPECTED_NODES"
    --cycles "$MAX_CYCLES"
    --payload "$PAYLOAD"
    --cpu "$CFG_CPU"
)
[[ -n "$CFG_IFACE" ]] && CMD+=(--iface "$CFG_IFACE")
CMD+=(${EXTRA_ARGS[@]+"${EXTRA_ARGS[@]}"})

if [[ "$CFG_CPU" -gt 0 ]] && command -v taskset >/dev/null 2>&1; then
    taskset -c 0 "${CMD[@]}"
else
    "${CMD[@]}"
fi
