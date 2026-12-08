#!/usr/bin/env bash
# ==============================================================================
# deploy_sod.sh — перекидывание файлов с ноутбука на 3 Linux-сервера по SSH
#
# Использование:
#   ./deploy_sod.sh                     # Отправить sod_raw.cpp и run_sod.sh на все 3 ПК
#   ./deploy_sod.sh file1.cpp file2.sh  # Отправить любые указанные файлы на все 3 ПК
#   ./deploy_sod.sh keys                # Один раз раздать SSH-ключ (чтобы не вводить пароль)
#   ./deploy_sod.sh net [IFACE]         # Настроить статический IP 10.10.10.10/24 на ноутбуке
#   ./deploy_sod.sh pull                # Скачать *.csv и *.log с 3 ПК в локальную папку
#
# Опции (перед командой или файлами):
#   -u, --user USER   Имя пользователя на серверах (по умолчанию: текущий $USER)
#   -d, --dir  DIR    Подпапка в домашнем каталоге серверов (по умолчанию: sod -> ~/sod)
#   -h, --help        Справка
# ==============================================================================
set -uo pipefail

# --- Настройки (при необходимости поменяйте IP или пользователя здесь) --------
REMOTE_USER="${REMOTE_USER:-$USER}"
REMOTE_SUBDIR="${REMOTE_SUBDIR:-sod}"
NODES=("10.10.10.0" "10.10.10.1" "10.10.10.2")
LAPTOP_IP="10.10.10.10/24"
# ------------------------------------------------------------------------------

SSH_OPTS=(
    -o ConnectTimeout=5
    -o StrictHostKeyChecking=accept-new
)

usage() {
    cat <<EOF
Использование:
  $0 [опции]                      Отправить sod_raw.cpp и run_sod.sh на все 3 сервера
  $0 [опции] <файл1> [файл2 ...]  Отправить конкретные файлы на все 3 сервера
  $0 [опции] keys                 Один раз скопировать SSH-ключ на 3 сервера (без пароля далее)
  $0 [опции] net [IFACE]          Назначить ноутбуку IP ${LAPTOP_IP} (Wi-Fi сохранится)
  $0 [опции] pull                 Забрать *.csv и *.log с 3 серверов после теста

Опции:
  -u, --user USER   Имя пользователя на серверах (сейчас: ${REMOTE_USER})
  -d, --dir  DIR    Папка внутри ~ на серверах (сейчас: ~/${REMOTE_SUBDIR})
  -h, --help        Показать эту справку

Серверы: ${NODES[*]}
Совет: после перекидывания файлов отсоедините кабель ноутбука от коммутатора перед замером.
EOF
}

detect_laptop_eth() {
    local dev name state carrier fallback_up="" fallback_any=""
    for dev in /sys/class/net/*; do
        [[ -e "$dev" ]] || continue
        name="$(basename "$dev")"
        case "$name" in lo|wl*|ww*|docker*|br-*|br_*|veth*|virbr*|tun*|tap*|wg*|zt*|tailscale*) continue ;; esac
        [[ -d "${dev}/wireless" ]] && continue
        state="$(cat "${dev}/operstate" 2>/dev/null || echo down)"
        carrier="$(cat "${dev}/carrier" 2>/dev/null || echo 0)"
        if [[ "$state" == "up" && "$carrier" == "1" ]]; then
            echo "$name"; return 0
        fi
        [[ -z "$fallback_any" ]] && fallback_any="$name"
    done
    [[ -n "$fallback_any" ]] && { echo "$fallback_any"; return 0; }
    return 1
}

cmd_net() {
    local iface="${1:-}"
    if [[ -z "$iface" ]]; then
        iface="$(detect_laptop_eth || true)"
    fi
    if [[ -z "$iface" ]]; then
        echo "Ошибка: не найден проводной Ethernet-интерфейс. Укажите вручную: $0 net <IFACE>" >&2
        ip -br link >&2
        exit 1
    fi
    echo "[NET] Настройка интерфейса ${iface} -> ${LAPTOP_IP} (без шлюза и без IPv6)..."
    if command -v nmcli >/dev/null 2>&1; then
        sudo nmcli con delete lab-eth >/dev/null 2>&1 || true
        sudo nmcli con add type ethernet ifname "$iface" con-name lab-eth \
            ipv4.method manual ipv4.addresses "$LAPTOP_IP" \
            ipv4.never-default yes ipv6.method disabled >/dev/null
        sudo nmcli con up lab-eth
    else
        sudo ip addr flush dev "$iface" 2>/dev/null || true
        sudo ip addr add "$LAPTOP_IP" dev "$iface"
        sudo ip link set dev "$iface" up
    fi
    echo "[NET] Проверка связи с серверами:"
    for ip in "${NODES[@]}"; do
        if ping -c 1 -W 1 "$ip" >/dev/null 2>&1; then
            echo "  [OK]  ${ip} доступен"
        else
            echo "  [--]  ${ip} не отвечает (проверьте IP на сервере и кабель)"
        fi
    done
}

cmd_keys() {
    local key="${HOME}/.ssh/id_ed25519"
    if [[ ! -f "$key" ]]; then
        echo "[KEYS] Создаём SSH-ключ ${key}..."
        mkdir -p "${HOME}/.ssh"
        chmod 700 "${HOME}/.ssh"
        ssh-keygen -t ed25519 -N "" -f "$key"
    fi
    for ip in "${NODES[@]}"; do
        echo "[KEYS] Копирование ключа на ${REMOTE_USER}@${ip} (введите пароль сервера один раз):"
        ssh-copy-id "${SSH_OPTS[@]}" -i "${key}.pub" "${REMOTE_USER}@${ip}" || \
            echo "  [ERR] Не удалось скопировать ключ на ${ip}" >&2
    done
    echo "[KEYS] Готово. Теперь перекидывание файлов пойдёт без ввода паролей."
}

cmd_pull() {
    local out_dir="results_$(date +%Y%m%d_%H%M%S)"
    mkdir -p "$out_dir"
    echo "[PULL] Скачивание *.csv и *.log в ./${out_dir}/..."
    local idx=0
    for ip in "${NODES[@]}"; do
        idx=$((idx + 1))
        local dest="${out_dir}/node${idx}_${ip}"
        mkdir -p "$dest"
        if ssh "${SSH_OPTS[@]}" "${REMOTE_USER}@${ip}" \
            "cd \"\$HOME/${REMOTE_SUBDIR}\" 2>/dev/null && shopt -s nullglob; files=(*.csv *.log); (( \${#files[@]} > 0 )) && tar -cf - \"\${files[@]}\"" \
            | tar -C "$dest" -xf - 2>/dev/null; then
            local cnt
            cnt="$(find "$dest" -maxdepth 1 -type f | wc -l)"
            if [[ "$cnt" -gt 0 ]]; then
                echo "  [OK]  ${ip} -> ${dest}/ (${cnt} файл.)"
            else
                echo "  [--]  ${ip}: файлов .csv/.log пока нет"
                rmdir "$dest" 2>/dev/null || true
            fi
        else
            echo "  [ERR] ${ip}: не удалось подключиться" >&2
            rmdir "$dest" 2>/dev/null || true
        fi
    done
}

cmd_push() {
    local files=("$@")
    stage=""
    stage="$(mktemp -d)"
    trap 'rm -rf "$stage"' EXIT

    local has_cpp=0
    if [[ ${#files[@]} -eq 0 ]]; then
        # Режим по умолчанию: ищем sod_raw.cpp (или sod_raw (1).cpp) и run_sod.sh
        if [[ -f "sod_raw.cpp" ]]; then
            cp -p "sod_raw.cpp" "${stage}/sod_raw.cpp"
            has_cpp=1
        elif [[ -f "sod_raw (1).cpp" ]]; then
            echo "[INFO] Найден 'sod_raw (1).cpp' — отправляю на серверы под именем 'sod_raw.cpp'"
            cp -p "sod_raw (1).cpp" "${stage}/sod_raw.cpp"
            has_cpp=1
        fi

        if [[ -f "run_sod.sh" ]]; then
            cp -p "run_sod.sh" "${stage}/run_sod.sh"
        fi

        if [[ -f "config.ini" ]]; then
            cp -p "config.ini" "${stage}/config.ini"
        fi

        if [[ -z "$(ls -A "$stage")" ]]; then
            echo "Ошибка: в текущей папке не найдены sod_raw.cpp и run_sod.sh." >&2
            echo "Укажите файлы явно: $0 <файл1> [файл2 ...]" >&2
            exit 1
        fi
    else
        for f in "${files[@]}"; do
            if [[ ! -e "$f" ]]; then
                echo "Ошибка: файл не найден: $f" >&2
                exit 1
            fi
            cp -rp "$f" "$stage/"
            [[ "$(basename "$f")" == "sod_raw.cpp" ]] && has_cpp=1
        done
    fi

    echo "[PUSH] Отправляемые файлы -> ~/${REMOTE_SUBDIR}/:"
    ls -1 "$stage" | sed 's/^/  - /'
    echo

    # Одна SSH-сессия на сервер: создать папку, распаковать, дать +x скриптам, сбросить старый бинарник
    local remote_cmd="mkdir -p \"\$HOME/${REMOTE_SUBDIR}\" && tar -C \"\$HOME/${REMOTE_SUBDIR}\" -xf - && chmod +x \"\$HOME/${REMOTE_SUBDIR}\"/*.sh 2>/dev/null || true"
    if [[ $has_cpp -eq 1 ]]; then
        remote_cmd="${remote_cmd}; rm -f \"\$HOME/${REMOTE_SUBDIR}/sod_raw\" \"\$HOME/${REMOTE_SUBDIR}/sod_raw_debug\" \"\$HOME/${REMOTE_SUBDIR}/sod_config_fuzzer\""
    fi

    local ok=0 fail=0
    for ip in "${NODES[@]}"; do
        printf "  -> %s@%s ... " "$REMOTE_USER" "$ip"
        if tar -C "$stage" -cf - . | ssh "${SSH_OPTS[@]}" "${REMOTE_USER}@${ip}" "$remote_cmd"; then
            echo "OK"
            ok=$((ok + 1))
        else
            echo "ОШИБКА"
            fail=$((fail + 1))
        fi
    done

    echo
    echo "[ИТОГО] Успешно: ${ok}/${#NODES[@]}, ошибок: ${fail}"
    if [[ $ok -gt 0 ]]; then
        echo "Теперь можно отключить кабель ноутбука от коммутатора и запускать ./run_sod.sh на серверах."
    fi
    [[ $fail -eq 0 ]]
}

# --- Разбор опций -------------------------------------------------------------
ARGS=()
while [[ $# -gt 0 ]]; do
    case "$1" in
        -u|--user) REMOTE_USER="${2:?Укажите имя пользователя после $1}"; shift 2 ;;
        -d|--dir)  REMOTE_SUBDIR="${2:?Укажите имя папки после $1}"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *)         ARGS+=("$1"); shift ;;
    esac
done

case "${ARGS[0]:-}" in
    net)  cmd_net  "${ARGS[@]:1}" ;;
    keys) cmd_keys ;;
    pull) cmd_pull ;;
    *)    cmd_push "${ARGS[@]}" ;;
esac
