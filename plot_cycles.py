#!/usr/bin/env python3
"""
plot_cycles.py — визуализация логов циклов (CSV).

Поддерживает колонки формата:
node,phase,prep_us,tx_us,cycle_us,wait_us,merge_us,peers,retry,rc,rtt_first_us

Режимы (--mode или переменная MODE ниже):
  - "both"   : на каждой картинке сразу оба графика (по умолчанию):
               1) по циклам (палочная диаграмма + скользящие среднее/медиана + общие среднее и медиана)
               2) гистограмма распределения времени (со средним, медианой, p99 и сводкой метрик)
  - "cycles" : только график по циклам (X = phase, Y = cycle_us)
  - "median" : только среднее и медиана (скользящие среднее/медиана по окнам + гистограмма распределения)
"""

import argparse
import csv
import os
import sys
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.ticker as mticker
import numpy as np

# ================= НАСТРОЙКИ ПО УМОЛЧАНИЮ =================
# Можно менять прямо здесь или переопределять флагами командной строки.
MODE = "both"          # "both" | "cycles" | "median"
COLUMN = "cycle_us"    # Метрика из CSV: cycle_us, wait_us, tx_us, prep_us, merge_us, rtt_first_us
Y_LIMIT = 400.0        # Верхняя граница по Y (мкс) для графика по циклам; None = авто по данным
Y_STEP = 20.0          # Шаг делений оси Y (мкс); None = авто
MAX_POINTS = 2000000    # Максимум циклов для отрисовки (None = все циклы)
ROLLING_WINDOW = None  # Окно скользящего среднего/медианы (None = подбирается автоматически)
HIST_BINS = 80         # Количество корзин гистограммы распределения
HIST_LOG_Y = False     # Логарифмическая ось Y на гистограмме (удобно, чтобы видеть редкие выбросы)
TZ_LOW = 100.0         # Нижняя граница ТЗ (мкс); None = не рисовать
TZ_HIGH = 200.0        # Верхняя граница ТЗ (мкс); None = не рисовать
ONLY_RC_ZERO = True    # Брать только успешные циклы (rc == 0)
DPI = 140              # Разрешение PNG
# ==========================================================


def load_csv(path, column="cycle_us", only_rc_zero=True):
    """Читает CSV и возвращает словарь {node_id: (phases_np, values_np)}."""
    raw = {}
    with open(path, newline="", encoding="utf-8-sig") as f:
        reader = csv.DictReader(f)
        if not reader.fieldnames or column not in reader.fieldnames:
            raise ValueError(
                f"Колонка '{column}' не найдена в {path}. "
                f"Доступные колонки: {reader.fieldnames}"
            )
        for row in reader:
            try:
                rc = int(row["rc"])
                if only_rc_zero and rc != 0:
                    continue
                node = int(row["node"])
                phase = int(row["phase"])
                val = float(row[column])
            except (KeyError, ValueError, TypeError):
                continue
            raw.setdefault(node, []).append((phase, val))

    result = {}
    for node, pts in sorted(raw.items()):
        pts.sort(key=lambda x: x[0])
        phases = np.fromiter((p for p, _ in pts), dtype=np.int64, count=len(pts))
        vals = np.fromiter((v for _, v in pts), dtype=np.float64, count=len(pts))
        result[node] = (phases, vals)
    return result


def compute_rolling_stats(xs, ys, window):
    """
    Считает скользящее среднее и скользящую медиану по блокам (окнам).
    Работает быстро даже на миллионах точек.
    """
    n = len(ys)
    if n == 0:
        return np.array([]), np.array([]), np.array([]), 1

    if window is None:
        if n <= 30:
            window = max(1, min(3, n))
        else:
            # Делим ряд примерно на 300 окон для гладкой и информативной кривой
            window = max(10, n // 300)
    window = max(1, min(window, n))

    if n <= 2000 and window <= 50:
        half = window // 2
        roll_mean = np.empty(n, dtype=np.float64)
        roll_med = np.empty(n, dtype=np.float64)
        for i in range(n):
            lo = max(0, i - half)
            hi = min(n, i + half + 1)
            seg = ys[lo:hi]
            roll_mean[i] = np.mean(seg)
            roll_med[i] = np.median(seg)
        return xs.astype(np.float64), roll_mean, roll_med, window

    n_blocks = n // window
    if n_blocks == 0:
        return (
            np.array([float(np.mean(xs))]),
            np.array([float(np.mean(ys))]),
            np.array([float(np.median(ys))]),
            window,
        )

    trimmed_n = n_blocks * window
    xs_blk = xs[:trimmed_n].reshape(n_blocks, window)
    ys_blk = ys[:trimmed_n].reshape(n_blocks, window)

    bx = xs_blk.mean(axis=1)
    bmean = ys_blk.mean(axis=1)
    bmed = np.median(ys_blk, axis=1)

    if trimmed_n < n:
        bx = np.append(bx, float(xs[trimmed_n:].mean()))
        bmean = np.append(bmean, float(ys[trimmed_n:].mean()))
        bmed = np.append(bmed, float(np.median(ys[trimmed_n:])))

    return bx, bmean, bmed, window


def compute_summary(ys):
    """Вычисляет основные метрики выборки."""
    return {
        "n": len(ys),
        "min": float(np.min(ys)),
        "mean": float(np.mean(ys)),
        "median": float(np.median(ys)),
        "p95": float(np.percentile(ys, 95)),
        "p99": float(np.percentile(ys, 99)),
        "p999": float(np.percentile(ys, 99.9)),
        "max": float(np.max(ys)),
        "std": float(np.std(ys)),
        "u100": float(np.mean(ys < 100.0) * 100.0),
        "u200": float(np.mean(ys < 200.0) * 100.0),
    }


def draw_cycles_panel(ax, xs, ys, stats, node, column, y_limit, y_step,
                      tz_low, tz_high, window, show_bars=True, show_rolling=True):
    """Рисует график по циклам (палки и/или скользящие среднее и медиана)."""
    n = len(xs)

    if show_bars:
        if n <= 4000:
            ax.bar(xs, ys, width=0.8, color="#4C8CBF", edgecolor="none",
                   alpha=0.85, label=f"Циклы (узел {node})", zorder=2)
        else:
            # Для больших массивов (10k..300k+) группируем по пиксельным столбцам,
            # чтобы график строился за ~1 сек и не терял пики (от 0 до max в бине).
            n_cols = 2500
            edges = np.linspace(0, n, n_cols + 1, dtype=np.int64)
            bx = np.empty(n_cols, dtype=np.float64)
            bmax = np.empty(n_cols, dtype=np.float64)
            for i in range(n_cols):
                lo, hi = edges[i], edges[i + 1]
                if hi <= lo:
                    bx[i] = xs[min(lo, n - 1)]
                    bmax[i] = ys[min(lo, n - 1)]
                else:
                    bx[i] = 0.5 * (xs[lo] + xs[hi - 1])
                    bmax[i] = np.max(ys[lo:hi])
            ax.vlines(bx, 0.0, bmax, color="#4C8CBF", linewidth=0.9,
                      alpha=0.65, label=f"Циклы (пики, узел {node})", zorder=2)

    if show_rolling:
        rx, rmean, rmed, eff_win = compute_rolling_stats(xs, ys, window)
        ax.plot(rx, rmean, color="#FF7F0E", linewidth=1.8,
                label=f"Скользящее среднее (окно {eff_win})", zorder=4)
        ax.plot(rx, rmed, color="#9467BD", linewidth=2.0,
                label=f"Скользящая медиана (окно {eff_win})", zorder=5)

    # Горизонтальные линии общего среднего и медианы
    ax.axhline(stats["mean"], color="#D95F02", linestyle="-.", linewidth=1.6,
               label=f"Общее среднее: {stats['mean']:.2f} мкс", zorder=6)
    ax.axhline(stats["median"], color="#6A3D9A", linestyle="-", linewidth=1.8,
               label=f"Общая медиана (p50): {stats['median']:.2f} мкс", zorder=6)

    # Границы ТЗ
    if tz_low is not None:
        ax.axhline(tz_low, color="#2CA02C", linestyle="--", linewidth=1.4,
                   label=f"Граница ТЗ ({tz_low:.0f} мкс)", zorder=3)
    if tz_high is not None:
        ax.axhline(tz_high, color="#D62728", linestyle="--", linewidth=1.4,
                   label=f"Граница ТЗ ({tz_high:.0f} мкс)", zorder=3)

    ax.set_xlabel("Номер цикла (phase)", fontsize=11)
    ax.set_ylabel(f"{column} (мкс)", fontsize=11)

    if show_bars and show_rolling:
        subtitle = "По циклам + среднее и медиана"
    elif show_bars:
        subtitle = "Гистограмма (палки) по циклам"
    else:
        subtitle = "Динамика среднего и медианы по циклам"
    ax.set_title(
        f"Узел {node} — {subtitle} (показано циклов: {n:,})".replace(",", " "),
        fontsize=13,
    )

    ax.set_ylim(bottom=0)
    if y_limit is not None:
        ax.set_ylim(top=y_limit)
    else:
        top_auto = max(stats["max"] * 1.15, (tz_high or 0) * 1.1, 10.0)
        ax.set_ylim(top=top_auto)

    if y_step is not None and (y_limit is None or y_limit / y_step <= 40):
        ax.yaxis.set_major_locator(mticker.MultipleLocator(y_step))

    ax.grid(True, axis="y", alpha=0.35)
    ax.legend(loc="upper right", fontsize=9, framealpha=0.92, ncol=2)


def draw_distribution_panel(ax, ys, stats, node, column, y_limit,
                            hist_bins, hist_log_y, tz_low, tz_high):
    """Рисует гистограмму распределения значений с линиями среднего, медианы и p99."""
    if y_limit is not None:
        clipped = ys[ys <= y_limit]
        overflow = len(ys) - len(clipped)
        hist_range = (0.0, y_limit) if len(clipped) > 0 else (0.0, max(stats["max"], 1.0))
    else:
        clipped = ys
        overflow = 0
        lo = max(0.0, stats["min"] * 0.9)
        hi = max(stats["max"] * 1.05, lo + 1.0)
        hist_range = (lo, hi)

    bins = min(hist_bins, max(10, len(np.unique(clipped)) * 2)) if len(clipped) < 100 else hist_bins
    ax.hist(
        clipped,
        bins=bins,
        range=hist_range,
        color="#5B9BD5",
        edgecolor="#2B5B84",
        linewidth=0.5,
        alpha=0.82,
        label="Распределение циклов",
    )

    ax.axvline(stats["mean"], color="#D95F02", linestyle="-.", linewidth=2.0,
               label=f"Среднее: {stats['mean']:.2f} мкс")
    ax.axvline(stats["median"], color="#6A3D9A", linestyle="-", linewidth=2.2,
               label=f"Медиана (p50): {stats['median']:.2f} мкс")
    ax.axvline(stats["p99"], color="#E7298A", linestyle=":", linewidth=1.8,
               label=f"p99: {stats['p99']:.2f} мкс")

    if tz_low is not None and hist_range[0] <= tz_low <= hist_range[1]:
        ax.axvline(tz_low, color="#2CA02C", linestyle="--", linewidth=1.4,
                   label=f"ТЗ {tz_low:.0f} мкс")
    if tz_high is not None and hist_range[0] <= tz_high <= hist_range[1]:
        ax.axvline(tz_high, color="#D62728", linestyle="--", linewidth=1.4,
                   label=f"ТЗ {tz_high:.0f} мкс")

    if hist_log_y:
        ax.set_yscale("log")

    extra = f" (вне предела >{y_limit:.0f} мкс: {overflow})" if overflow > 0 else ""
    ax.set_title(
        f"Узел {node} — Гистограмма распределения {column} (среднее и медиана){extra}",
        fontsize=13,
    )
    ax.set_xlabel(f"{column} (мкс)", fontsize=11)
    ax.set_ylabel("Количество циклов" + (" (лог. шкала)" if hist_log_y else ""), fontsize=11)
    ax.grid(True, axis="y", alpha=0.35)
    ax.legend(loc="upper right", fontsize=9, framealpha=0.92)

    summary_lines = [
        f"n = {stats['n']:,}",
        f"min = {stats['min']:.2f} мкс",
        f"mean = {stats['mean']:.2f} мкс",
        f"median = {stats['median']:.2f} мкс",
        f"p95 = {stats['p95']:.2f} мкс",
        f"p99 = {stats['p99']:.2f} мкс",
        f"p99.9 = {stats['p999']:.2f} мкс",
        f"max = {stats['max']:.2f} мкс",
        f"sd = {stats['std']:.2f} мкс",
        f"<100 мкс: {stats['u100']:.2f}%",
        f"<200 мкс: {stats['u200']:.2f}%",
    ]
    summary_text = "\n".join(summary_lines).replace(",", " ")

    ax.text(
        0.015, 0.96, summary_text,
        transform=ax.transAxes,
        va="top", ha="left",
        fontsize=9,
        family="monospace",
        bbox=dict(boxstyle="round,pad=0.45", facecolor="white", edgecolor="#BBBBBB", alpha=0.92),
    )


def plot_node(xs, ys, node, out_path, mode, column, y_limit, y_step,
              window, hist_bins, hist_log_y, tz_low, tz_high, dpi):
    """Строит и сохраняет картинку для одного узла в выбранном режиме."""
    stats = compute_summary(ys)

    if mode == "both":
        fig, (ax1, ax2) = plt.subplots(
            2, 1, figsize=(16, 11),
            gridspec_kw={"height_ratios": [1.25, 1.0]}
        )
        draw_cycles_panel(
            ax1, xs, ys, stats, node, column, y_limit, y_step,
            tz_low, tz_high, window, show_bars=True, show_rolling=True
        )
        draw_distribution_panel(
            ax2, ys, stats, node, column, y_limit,
            hist_bins, hist_log_y, tz_low, tz_high
        )
    elif mode == "cycles":
        fig, ax1 = plt.subplots(1, 1, figsize=(16, 7))
        draw_cycles_panel(
            ax1, xs, ys, stats, node, column, y_limit, y_step,
            tz_low, tz_high, window, show_bars=True, show_rolling=False
        )
    elif mode == "median":
        fig, (ax1, ax2) = plt.subplots(
            2, 1, figsize=(16, 10),
            gridspec_kw={"height_ratios": [1.0, 1.1]}
        )
        draw_cycles_panel(
            ax1, xs, ys, stats, node, column, y_limit, y_step,
            tz_low, tz_high, window, show_bars=False, show_rolling=True
        )
        draw_distribution_panel(
            ax2, ys, stats, node, column, y_limit,
            hist_bins, hist_log_y, tz_low, tz_high
        )
    else:
        raise ValueError(f"Неизвестный режим: {mode}")

    fig.tight_layout(pad=2.0)
    fig.savefig(out_path, dpi=dpi)
    plt.close(fig)
    return stats


def parse_args():
    parser = argparse.ArgumentParser(
        description="Построение графиков по циклам, среднего и медианы из CSV-логов."
    )
    parser.add_argument(
        "files", nargs="+",
        help="Один или несколько CSV-файлов (например, node0.csv node1.csv)"
    )
    parser.add_argument(
        "-m", "--mode",
        choices=["both", "cycles", "median"],
        default=MODE,
        help="Режим графика: both (оба на одной картинке, по умолчанию), "
             "cycles (только по циклам), median (только среднее/медиана и распределение)"
    )
    parser.add_argument(
        "-c", "--col", default=COLUMN,
        help=f"Колонка CSV для анализа (по умолчанию: {COLUMN})"
    )
    parser.add_argument(
        "--y-limit", type=float, default=Y_LIMIT,
        help="Верхняя граница (мкс); передайте 0 для авто-масштаба без обрезки"
    )
    parser.add_argument(
        "--y-step", type=float, default=Y_STEP,
        help="Шаг сетки по Y (мкс); передайте 0 для авто"
    )
    parser.add_argument(
        "--max-points", type=int, default=MAX_POINTS if MAX_POINTS is not None else 0,
        help="Максимум циклов (0 = брать все циклы)"
    )
    parser.add_argument(
        "--window", type=int, default=ROLLING_WINDOW if ROLLING_WINDOW is not None else 0,
        help="Окно скользящего среднего/медианы (0 = авто)"
    )
    parser.add_argument(
        "--bins", type=int, default=HIST_BINS,
        help=f"Число корзин гистограммы (по умолчанию: {HIST_BINS})"
    )
    parser.add_argument(
        "--log-hist", action="store_true", default=HIST_LOG_Y,
        help="Логарифмическая ось Y на гистограмме распределения"
    )
    parser.add_argument(
        "--all-rc", action="store_true", default=not ONLY_RC_ZERO,
        help="Включать строки с любым rc (по умолчанию берутся только rc == 0)"
    )
    parser.add_argument(
        "-o", "--out-dir", default=".",
        help="Папка для сохранения PNG (по умолчанию: текущая)"
    )
    return parser.parse_args()


def main():
    args = parse_args()
    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    y_limit = None if (args.y_limit is not None and args.y_limit <= 0) else args.y_limit
    y_step = None if (args.y_step is not None and args.y_step <= 0) else args.y_step
    max_points = None if args.max_points <= 0 else args.max_points
    window = None if args.window <= 0 else args.window

    total_saved = 0
    for csv_path in args.files:
        if not os.path.isfile(csv_path):
            print(f"[ОШИБКА] Файл не найден: {csv_path}", file=sys.stderr)
            continue

        try:
            by_node = load_csv(csv_path, column=args.col, only_rc_zero=not args.all_rc)
        except Exception as exc:
            print(f"[ОШИБКА] Не удалось прочитать {csv_path}: {exc}", file=sys.stderr)
            continue

        if not by_node:
            print(f"[ПРЕДУПРЕЖДЕНИЕ] В файле {csv_path} нет подходящих данных.", file=sys.stderr)
            continue

        stem = Path(csv_path).stem
        for node, (xs, ys) in by_node.items():
            if max_points is not None and len(xs) > max_points:
                xs = xs[:max_points]
                ys = ys[:max_points]

            out_file = out_dir / f"{stem}_node{node}_{args.col}_{args.mode}.png"
            stats = plot_node(
                xs=xs,
                ys=ys,
                node=node,
                out_path=out_file,
                mode=args.mode,
                column=args.col,
                y_limit=y_limit,
                y_step=y_step,
                window=window,
                hist_bins=args.bins,
                hist_log_y=args.log_hist,
                tz_low=TZ_LOW,
                tz_high=TZ_HIGH,
                dpi=DPI,
            )
            total_saved += 1
            print(
                f"Сохранено: {out_file} | n={stats['n']} | "
                f"mean={stats['mean']:.2f} мкс | median={stats['median']:.2f} мкс | "
                f"p99={stats['p99']:.2f} мкс | max={stats['max']:.2f} мкс"
            )

    if total_saved == 0:
        sys.exit(1)


if __name__ == "__main__":
    main()
