#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
plot_sod_results.py — анализ всех 3 CSV-файлов sod_raw.cpp (без обрезки данных)
и построение 2 графиков со степенной (логарифмической, 10^n) шкалой:
  1) graph1_histogram.png  — Количество циклов (степенная ось Y: 10^0, 10^1, ...)
                             по промежуткам времени (ось X, мкс) для всех 3 узлов.
  2) graph2_timeseries.png — Время цикла (степенная ось Y, мкс) по номеру цикла
                             (ось X, seq) для всех 3 узлов без отбрасывания точек.

Запуск:
  python3 plot_sod_results.py
      (автоматически найдёт node1.csv, node2.csv, node3.csv в текущей папке
       или в самой свежей папке results_*/ от deploy_sod.sh pull)

  python3 plot_sod_results.py node1.csv node2.csv node3.csv
      (явно указать пути к файлам)

Дополнительные опции:
  --col total_us    Столбец для анализа (по умолчанию total_us; можно: net_us,
                    linux_rx_us, calc_us, linux_tx_us, linux_sum_us)
  --overlay         На 2-м графике наложить все 3 узла на одни оси (по умолчанию
                    3 синхронные панели друг под другом, чтобы узлы не перекрывались)
  --out-dir DIR     Папка для сохранения PNG (по умолчанию текущая)
  --no-show         Только сохранить PNG, не открывать интерактивные окна
"""

import argparse
import csv
import glob
import math
import os
import sys
from pathlib import Path

import numpy as np
import matplotlib

# Автоматически отключаем GUI-бэкенд, если скрипт запущен без дисплея (например, по SSH)
if "--no-show" in sys.argv or (
    sys.platform.startswith("linux") and not os.environ.get("DISPLAY") and not os.environ.get("WAYLAND_DISPLAY")
):
    matplotlib.use("Agg")

import matplotlib.pyplot as plt
from matplotlib.ticker import LogFormatterMathtext, LogLocator, FuncFormatter

try:
    import pandas as pd
    HAS_PANDAS = True
except ImportError:
    HAS_PANDAS = False

# Чтобы matplotlib не падал и не обрезал данные на длинных прогонах (2,4 млн+ точек)
plt.rcParams["agg.path.chunksize"] = 100000
plt.rcParams["path.simplify"] = False
plt.rcParams["axes.edgecolor"] = "#333333"
plt.rcParams["axes.linewidth"] = 0.8

COLORS = ["#1f5a8a", "#d95f02", "#1b9e77", "#7570b3", "#e7298a"]


def discover_csv_files() -> list[str]:
    """Ищет node1..3.csv в текущей папке или в последней папке results_*."""
    # 1. Текущая папка
    local = sorted(
        p for p in (glob.glob("node*.csv") + glob.glob("node*.scv"))
        if os.path.isfile(p)
    )
    if len(local) >= 3:
        return local[:3]

    # 2. Последняя папка results_YYYYMMDD_HHMMSS от ./deploy_sod.sh pull
    res_dirs = sorted(
        (d for d in glob.glob("results_*") if os.path.isdir(d)),
        reverse=True,
    )
    for rdir in res_dirs:
        found = sorted(
            p for p in (
                glob.glob(os.path.join(rdir, "**", "*.csv"), recursive=True)
                + glob.glob(os.path.join(rdir, "**", "*.scv"), recursive=True)
            )
            if os.path.isfile(p)
        )
        if found:
            return found

    if local:
        return local

    # 3. Любые CSV в текущей папке
    any_csv = sorted(p for p in glob.glob("*.csv") if os.path.isfile(p))
    return any_csv


def load_node_csv(path: str, col: str) -> dict:
    """Читает 100% строк CSV-файла без обрезки и сэмплирования."""
    if HAS_PANDAS:
        # Определяем разделитель по первой строке (поддерживает ',' и ';')
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            header = f.readline()
        sep = ";" if header.count(";") > header.count(",") else ","
        usecols = ["seq", col]
        if "complete" in header:
            usecols.append("complete")
        df = pd.read_csv(
            path,
            sep=sep,
            usecols=usecols,
            dtype={"seq": np.int64, col: np.float64},
            engine="c",
        )
        seq = df["seq"].to_numpy(dtype=np.int64, copy=False)
        val = df[col].to_numpy(dtype=np.float64, copy=False)
        complete = (
            int(df["complete"].sum()) if "complete" in df.columns else len(seq)
        )
    else:
        seqs, vals = [], []
        complete = 0
        with open(path, "r", encoding="utf-8", errors="replace", newline="") as f:
            sample = f.readline()
            f.seek(0)
            delim = ";" if sample.count(";") > sample.count(",") else ","
            reader = csv.DictReader(f, delimiter=delim)
            for row in reader:
                seqs.append(int(row["seq"]))
                vals.append(float(row[col]))
                if "complete" in row and row["complete"]:
                    complete += int(row["complete"])
                else:
                    complete += 1
        seq = np.asarray(seqs, dtype=np.int64)
        val = np.asarray(vals, dtype=np.float64)

    # Убираем только NaN/Inf, если вдруг попались битые строки (реальные выбросы НЕ трогаем)
    finite_mask = np.isfinite(val)
    if not np.all(finite_mask):
        seq = seq[finite_mask]
        val = val[finite_mask]

    stem = Path(path).stem
    parent = Path(path).parent.name
    label = f"{stem} ({parent})" if parent and parent.startswith("node") and stem not in parent else stem
    return {
        "path": path,
        "label": label,
        "seq": seq,
        "val": val,
        "complete": complete,
        "n": len(val),
    }


def print_summary(datasets: list[dict], col: str) -> None:
    """Печатает полную статистику по каждому файлу и общую по всем 3 файлам."""
    print(f"\n=== Сводка по столбцу '{col}' (100% данных, без обрезки) ===")
    all_vals = []
    for ds in datasets:
        v = ds["val"]
        n = ds["n"]
        if n == 0:
            print(f"  {ds['label']}: файл пуст")
            continue
        all_vals.append(v)
        p50, p99, p999 = np.percentile(v, [50.0, 99.0, 99.9])
        over100 = int(np.sum(v > 100.0))
        over200 = int(np.sum(v > 200.0))
        over250 = int(np.sum(v > 250.0))
        print(
            f"  {ds['label']:16s} | n={n:>9,d} | полных={ds['complete']:>9,d} | "
            f"min={v.min():6.2f} | mean={v.mean():6.2f} | p50={p50:6.2f} | "
            f"p99={p99:6.2f} | p99.9={p999:6.2f} | max={v.max():8.2f} мкс | "
            f">100: {over100:,d} | >200: {over200:,d} | >250: {over250:,d}"
        )

    if len(all_vals) > 1:
        comb = np.concatenate(all_vals)
        p50, p99, p999 = np.percentile(comb, [50.0, 99.0, 99.9])
        print("-" * 118)
        print(
            f"  {'ВСЕ 3 УЗЛА':16s} | n={len(comb):>9,d} | "
            f"min={comb.min():6.2f} | mean={comb.mean():6.2f} | p50={p50:6.2f} | "
            f"p99={p99:6.2f} | p99.9={p999:6.2f} | max={comb.max():8.2f} мкс | "
            f">100: {int(np.sum(comb > 100.0)):,d} | >200: {int(np.sum(comb > 200.0)):,d} | "
            f">250: {int(np.sum(comb > 250.0)):,d}"
        )
    print()


def build_time_bins(global_max: float) -> tuple[np.ndarray, list[str]]:
    """
    Формирует интервалы времени по оси X (мкс), согласованные с sod_raw.cpp,
    и автоматически добавляет верхние степенные интервалы, если есть выбросы > 400 мкс,
    чтобы ни один цикл не был обрезан.
    """
    edges = [0.0, 50.0, 75.0, 100.0, 125.0, 150.0, 175.0, 200.0, 225.0, 250.0, 300.0, 400.0]
    if global_max > 400.0:
        edges.append(1000.0)
    if global_max > 1000.0:
        edges.append(5000.0)
    if global_max > 5000.0:
        edges.append(20000.0)
    edges.append(np.inf)

    labels = []
    for i in range(len(edges) - 1):
        lo, hi = edges[i], edges[i + 1]
        if math.isinf(hi):
            labels.append(f">{int(lo)}")
        else:
            labels.append(f"{int(lo)}–{int(hi)}")
    return np.array(edges, dtype=np.float64), labels


def plot_graph1_histogram(datasets: list[dict], col: str, out_path: str):
    """
    График 1:
      - Ось X: промежутки времени (мкс)
      - Ось Y: количество циклов со степенным делением (10^0, 10^1, 10^2, ...)
      - Все 3 файла на одном графике (группированные столбцы), все данные учтены.
    """
    global_max = max(ds["val"].max() for ds in datasets if ds["n"] > 0)
    edges, bin_labels = build_time_bins(global_max)
    n_bins = len(bin_labels)
    n_nodes = len(datasets)

    counts_list = []
    for ds in datasets:
        # Все отрицательные (если бы вдруг встретились) попадут в первый бин
        v_clipped_lo = np.maximum(ds["val"], 0.0)
        cnt, _ = np.histogram(v_clipped_lo, bins=edges)
        counts_list.append(cnt)

    max_count = max(int(c.max()) for c in counts_list) if counts_list else 1
    max_exp = max(1, int(math.ceil(math.log10(max_count * 3.0))))

    fig, ax = plt.subplots(figsize=(13.5, 6.5))
    fig.patch.set_facecolor("white")

    x = np.arange(n_bins, dtype=np.float64)
    total_bar_width = 0.80
    bar_w = total_bar_width / max(1, n_nodes)

    for idx, (ds, cnt) in enumerate(zip(datasets, counts_list)):
        offset = (idx - (n_nodes - 1) / 2.0) * bar_w
        color = COLORS[idx % len(COLORS)]
        # На логарифмической оси рисуем только ненулевые столбцы (ноль не имеет log10)
        nz = cnt > 0
        bars = ax.bar(
            x[nz] + offset,
            cnt[nz],
            width=bar_w * 0.92,
            color=color,
            edgecolor="#1a1a1a",
            linewidth=0.6,
            label=f"{ds['label']} (n={ds['n']:,d}, p50={np.median(ds['val']):.1f} мкс, max={ds['val'].max():.1f} мкс)",
            zorder=3,
        )
        # Подписи точного числа циклов над каждым ненулевым столбцом
        for b, val_cnt in zip(bars, cnt[nz]):
            ax.text(
                b.get_x() + b.get_width() / 2.0,
                val_cnt * 1.15,
                f"{int(val_cnt):,d}".replace(",", " "),
                ha="center",
                va="bottom",
                fontsize=7.2 if n_nodes >= 3 else 8.2,
                rotation=90 if (n_nodes >= 3 and val_cnt >= 100) else 0,
                color="#111111",
                zorder=5,
            )

    # Степенная (логарифмическая) шкала по Y: 10^0, 10^1, 10^2, ...
    ax.set_yscale("log", base=10)
    ax.set_ylim(0.5, 10 ** (max_exp + 0.65))
    ax.yaxis.set_major_locator(LogLocator(base=10.0, numticks=max_exp + 3))
    ax.yaxis.set_major_formatter(LogFormatterMathtext(base=10.0))
    ax.yaxis.set_minor_locator(LogLocator(base=10.0, subs=np.arange(2, 10) * 0.1, numticks=60))

    # Вертикальные маркеры целевых порогов бюджета (100, 200, 250 мкс)
    for thresh, tlabel, tcol in [
        (100.0, "100 мкс (бюджет Linux/сети)", "#2b6cb0"),
        (200.0, "200 мкс (активное окно)", "#b7791f"),
        (250.0, "250 мкс (дедлайн T)", "#c53030"),
    ]:
        pos_idx = np.where(edges == thresh)[0]
        if len(pos_idx) > 0:
            vx = pos_idx[0] - 0.5
            ax.axvline(vx, color=tcol, linestyle="--", linewidth=1.2, alpha=0.85, zorder=2)
            ax.text(
                vx + 0.06,
                10 ** (max_exp + 0.52),
                tlabel,
                color=tcol,
                fontsize=8.2,
                fontweight="bold",
                va="top",
                ha="left",
                bbox=dict(boxstyle="round,pad=0.15", facecolor="white", edgecolor="none", alpha=0.8),
            )

    ax.set_xticks(x)
    ax.set_xticklabels(bin_labels, fontsize=9.5, rotation=20, ha="right")
    ax.set_xlabel(f"Промежутки времени ({col}), мкс", fontsize=11, fontweight="bold")
    ax.set_ylabel("Количество циклов (степенная шкала, $10^n$)", fontsize=11, fontweight="bold")
    ax.set_title(
        f"График 1. Распределение количества циклов по промежуткам времени — все {n_nodes} узла (без обрезки)",
        fontsize=12.5,
        fontweight="bold",
        pad=12,
    )
    ax.grid(True, which="major", axis="y", linestyle="-", linewidth=0.6, alpha=0.55, color="#888888", zorder=0)
    ax.grid(True, which="minor", axis="y", linestyle=":", linewidth=0.45, alpha=0.4, color="#aaaaaa", zorder=0)
    ax.spines["top"].set_visible(False)
    ax.spines["right"].set_visible(False)
    ax.legend(loc="upper right", fontsize=8.8, frameon=True, facecolor="white", edgecolor="#cccccc")

    fig.tight_layout()
    fig.savefig(out_path, dpi=220, bbox_inches="tight")
    print(f"[OK] Сохранён график 1: {out_path}")
    return fig


def _format_power_ticks(y, _pos):
    """Форматирует деления степенной оси времени в понятном виде (10^1=10, 10^2=100 и т.д.)."""
    if y <= 0:
        return ""
    exp = math.log10(y)
    if abs(exp - round(exp)) < 1e-6:
        e = int(round(exp))
        val = 10 ** e
        if val >= 1:
            return f"$10^{{{e}}}$\n({int(val)})"
        return f"$10^{{{e}}}$"
    return f"{y:g}"


def plot_graph2_timeseries(datasets: list[dict], col: str, out_path: str, overlay: bool = False):
    """
    График 2:
      - Ось X: номер цикла (seq), 100% диапазона без обрезки
      - Ось Y: время цикла (мкс) со степенным (логарифмическим, 10^n) разделением оси
        для наглядного отображения одновременно базовой задержки и редких выбросов.
      - Все точки из всех 3 файлов (path.simplify=False, rasterized=True) + подсветка
        выбросов >200 мкс и >250 мкс.
    """
    n_nodes = len(datasets)
    # Общие границы Y по всем 3 файлам (без обрезки минимумов и максимумов!)
    g_min = min(max(float(ds["val"].min()), 0.1) for ds in datasets if ds["n"] > 0)
    g_max = max(float(ds["val"].max()) for ds in datasets if ds["n"] > 0)
    y_lo = 10 ** math.floor(math.log10(min(g_min, 10.0)))
    y_hi = 10 ** math.ceil(math.log10(max(g_max * 1.4, 300.0)))

    def style_ts_axis(ax, title_text: str):
        ax.set_yscale("log", base=10)
        ax.set_ylim(y_lo, y_hi)
        ax.yaxis.set_major_locator(LogLocator(base=10.0, numticks=12))
        ax.yaxis.set_major_formatter(FuncFormatter(_format_power_ticks))
        ax.yaxis.set_minor_locator(LogLocator(base=10.0, subs=np.arange(2, 10) * 0.1, numticks=80))

        # Пороги бюджета 100 / 200 / 250 мкс
        ax.axhline(100.0, color="#2b6cb0", linestyle=":", linewidth=1.0, alpha=0.8, label="100 мкс")
        ax.axhline(200.0, color="#b7791f", linestyle="--", linewidth=1.1, alpha=0.85, label="200 мкс (активное окно)")
        ax.axhline(250.0, color="#c53030", linestyle="-.", linewidth=1.2, alpha=0.9, label="250 мкс (дедлайн T)")

        ax.grid(True, which="major", axis="both", linestyle="-", linewidth=0.55, alpha=0.5, color="#888888")
        ax.grid(True, which="minor", axis="y", linestyle=":", linewidth=0.4, alpha=0.35, color="#aaaaaa")
        ax.spines["top"].set_visible(False)
        ax.spines["right"].set_visible(False)
        if title_text:
            ax.set_title(title_text, fontsize=10.5, fontweight="bold", loc="left", pad=4)

    if overlay:
        fig, ax = plt.subplots(figsize=(14.0, 6.2))
        fig.patch.set_facecolor("white")
        for idx, ds in enumerate(datasets):
            seq = ds["seq"]
            val = np.maximum(ds["val"], 0.1)
            color = COLORS[idx % len(COLORS)]
            ax.plot(
                seq,
                val,
                color=color,
                linewidth=0.45,
                alpha=0.72,
                rasterized=True,
                label=f"{ds['label']} (n={ds['n']:,d}, p50={np.median(ds['val']):.1f}, max={ds['val'].max():.1f} мкс)",
            )
            over250 = ds["val"] > 250.0
            if np.any(over250):
                ax.scatter(
                    seq[over250],
                    val[over250],
                    s=14,
                    color="#c53030",
                    marker="x",
                    zorder=5,
                )
        style_ts_axis(ax, "")
        ax.set_xlabel("Номер цикла (seq)", fontsize=11, fontweight="bold")
        ax.set_ylabel(f"Время ({col}), мкс (степенная шкала $10^n$)", fontsize=11, fontweight="bold")
        ax.set_title(
            f"График 2. Время цикла по номеру цикла — все {n_nodes} узла (все данные без обрезки)",
            fontsize=12.5,
            fontweight="bold",
            pad=10,
        )
        ax.legend(loc="upper right", fontsize=8.5, ncol=2, frameon=True, facecolor="white", edgecolor="#cccccc")
    else:
        fig, axes = plt.subplots(
            n_nodes,
            1,
            figsize=(14.0, 3.3 * n_nodes + 1.0),
            sharex=True,
            sharey=True,
            squeeze=False,
        )
        fig.patch.set_facecolor("white")
        axes_flat = axes.ravel()

        for idx, (ax, ds) in enumerate(zip(axes_flat, datasets)):
            seq = ds["seq"]
            val = np.maximum(ds["val"], 0.1)
            color = COLORS[idx % len(COLORS)]

            # Рисуем 100% точек без сэмплирования и упрощения (rasterized ускоряет рендер PNG/PDF)
            ax.plot(
                seq,
                val,
                color=color,
                linewidth=0.45,
                alpha=0.85,
                rasterized=True,
                label=f"{ds['label']} ({col})",
            )

            # Отдельно подсвечиваем все циклы > 200 мкс и > 250 мкс, чтобы редкие пики были видны сразу
            over200 = (ds["val"] > 200.0) & (ds["val"] <= 250.0)
            over250 = ds["val"] > 250.0
            if np.any(over200):
                ax.scatter(
                    seq[over200],
                    val[over200],
                    s=10,
                    color="#d69e2e",
                    alpha=0.85,
                    zorder=4,
                    label=f"200..250 мкс ({int(np.sum(over200)):,d})",
                )
            if np.any(over250):
                ax.scatter(
                    seq[over250],
                    val[over250],
                    s=16,
                    color="#c53030",
                    marker="x",
                    zorder=5,
                    label=f">250 мкс ({int(np.sum(over250)):,d})",
                )

            p50 = float(np.median(ds["val"]))
            p99 = float(np.percentile(ds["val"], 99.0))
            subtitle = (
                f"{ds['label']}  |  циклов: {ds['n']:,d}  |  "
                f"p50 = {p50:.2f} мкс, p99 = {p99:.2f} мкс, max = {ds['val'].max():.2f} мкс"
            )
            style_ts_axis(ax, subtitle)
            ax.set_ylabel("Время, мкс\n(шкала $10^n$)", fontsize=9.5, fontweight="bold")
            ax.legend(loc="upper right", fontsize=8.0, ncol=3, frameon=True, facecolor="white", edgecolor="#dddddd")

        axes_flat[-1].set_xlabel("Номер цикла (seq)", fontsize=11, fontweight="bold")
        fig.suptitle(
            f"График 2. Время цикла ({col}) по номеру цикла — все {n_nodes} узла (100% данных, без обрезки)",
            fontsize=13,
            fontweight="bold",
            y=0.995,
        )

    fig.tight_layout(rect=[0, 0, 1, 0.975] if not overlay else None)
    fig.savefig(out_path, dpi=220, bbox_inches="tight")
    print(f"[OK] Сохранён график 2: {out_path}")
    return fig


def main():
    parser = argparse.ArgumentParser(
        description="Построение 2 графиков со степенными осями по всем 3 CSV-файлам sod_raw без обрезки данных."
    )
    parser.add_argument(
        "files",
        nargs="*",
        help="Пути к CSV-файлам (если не указаны — ищутся автоматически node*.csv или в results_*).",
    )
    parser.add_argument(
        "--col",
        default="total_us",
        choices=["total_us", "net_us", "linux_rx_us", "calc_us", "linux_tx_us", "linux_sum_us"],
        help="Столбец времени для анализа (по умолчанию: total_us).",
    )
    parser.add_argument(
        "--overlay",
        action="store_true",
        help="Наложить все 3 узла на одни оси на 2-м графике вместо 3 синхронных панелей.",
    )
    parser.add_argument(
        "--out-dir",
        default=".",
        help="Каталог для сохранения PNG-файлов (по умолчанию текущий).",
    )
    parser.add_argument(
        "--no-show",
        action="store_true",
        help="Только сохранить PNG, не открывать окна просмотра.",
    )
    args = parser.parse_args()

    files = args.files if args.files else discover_csv_files()
    if not files:
        print(
            "Ошибка: CSV-файлы не найдены.\n"
            "Укажите их явно: python3 plot_sod_results.py node1.csv node2.csv node3.csv",
            file=sys.stderr,
        )
        sys.exit(1)

    for f in files:
        if not os.path.isfile(f):
            print(f"Ошибка: файл не найден: {f}", file=sys.stderr)
            sys.exit(1)

    print(f"[INFO] Загружаю файлы ({len(files)} шт., 100% строк без обрезки):")
    datasets = []
    for f in files:
        ds = load_node_csv(f, args.col)
        print(f"  - {f} -> {ds['n']:,d} циклов")
        datasets.append(ds)

    datasets = [d for d in datasets if d["n"] > 0]
    if not datasets:
        print("Ошибка: во всех переданных файлах нет данных.", file=sys.stderr)
        sys.exit(1)

    print_summary(datasets, args.col)

    os.makedirs(args.out_dir, exist_ok=True)
    out1 = os.path.join(args.out_dir, f"graph1_histogram_{args.col}.png")
    out2 = os.path.join(args.out_dir, f"graph2_timeseries_{args.col}.png")

    plot_graph1_histogram(datasets, args.col, out1)
    plot_graph2_timeseries(datasets, args.col, out2, overlay=args.overlay)

    if not args.no_show and matplotlib.get_backend().lower() != "agg":
        plt.show()


if __name__ == "__main__":
    main()
