# SOD Raw Ethernet — развертывание, запуск и документация

МАИ, кафедра 307. Утюж И. А., Панченко В. С., 2026.
Репозиторий: https://github.com/vvrvika8/vika_ira

## Состав проекта

| Файл | Назначение |
|---|---|
| `sod_raw.cpp` | C++17: циклический обмен L2 через AF_PACKET, SOD2/SODH; конфигурация, диагностика, CSV. |
| `run_sod.sh` | Автосборка, RT-настройки, запуск, проверка, локальный тест, crash/fuzz и откат. |
| `deploy_sod.sh` | Передача файлов на три сервера по SSH и получение результатов. |
| `config.ini` | Параметры узла, Ethernet, тайминга, RT и вывода. |
| `plot_sod_results.py` | Обработка CSV (Pandas/NumPy/Matplotlib), гистограмма и временные ряды. |
| `node1.csv`, `node2.csv`, `node3.csv` | Измерения трех узлов, по 2 400 000 записей. |
| `README_RAW.md` | Этот документ: развертывание, команды и сборка документации. |
| `PMI_RAW.md` | Программа и методика испытаний (ГОСТ 19.301-79). |
| `PMI_RAW.pdf` | PDF, полученный из Markdown с помощью Pandoc. |

## 1. Подготовка выделенного стенда

Три физических сервера Linux с проводными PCIe Ethernet NIC (в отчете: enp1s0f0, 1 Гбит/с Full Duplex), коммутатор, управляющий ноутбук. Модели CPU и объем ОЗУ не зафиксированы; запишите вывод `lscpu`, `free -h`, `uname -a`, `ethtool -i enp1s0f0`.

На каждом сервере (Debian/Ubuntu):

```bash
sudo apt update
sudo apt install -y g++ openssh-server iproute2 ethtool gdb
sudo systemctl enable --now ssh
ip -br link
```

На сервере N=1, 2, 3 задайте уникальный адрес для SSH, заменив N числом и интерфейс фактическим именем:

```bash
sudo ip addr replace 10.10.10.N/24 dev enp1s0f0
sudo ip link set dev enp1s0f0 up
```

Для нового стенда рекомендуется адреса .1, .2, .3. В исходном отчете и массиве NODES в deploy_sod.sh указаны .0, .1, .2; .0 является адресом сети /24. При новой адресации исправьте массив NODES в скрипте на .1, .2, .3. SSH использует IP, но рабочий обмен SOD идет непосредственно на уровне Ethernet L2, без UDP/IP.

## 2. Доставка и проверка

На ноутбуке распакуйте архив проекта или клонируйте репозиторий и перейдите в каталог, содержащий sod_raw.cpp, run_sod.sh, deploy_sod.sh и config.ini.

```bash
git clone https://github.com/vvrvika8/vika_ira.git
cd vika_ira
chmod +x run_sod.sh deploy_sod.sh
./deploy_sod.sh net
./deploy_sod.sh -u USER keys
./deploy_sod.sh -u USER
```

USER замените именем пользователя на серверах. Если репозиторий имеет вложенную структуру, перейдите в соответствующую папку проекта. При необходимости доставьте те же файлы вручную по SSH.

На каждом сервере проверьте готовность. Для RT-настройки загрузчика используйте режим setup только на выделенном стенде, имея резервную копию настроек и доступ к локальной консоли. Перезагрузка нужна при изменении GRUB.

```bash
cd ~/sod
./run_sod.sh status
sudo ethtool enp1s0f0
```

Рабочее ядро CPU 2, SCHED_FIFO 50, IRQ/RPS на CPU 0. В финальном прогоне rx-usecs=0, tx-usecs=0. Перед измерением отключите ноутбук от коммутатора.

## 3. Испытания

На всех трех серверах одновременно запустите короткий тест (N замените номером 1, 2 или 3).

```bash
./run_sod.sh N 3 40000 2048 --config config.ini --csv nodeN_short.csv
```

Длительный прогон, 10 мин, по 2 400 000 циклов на узел. Команды ниже воспроизводят нагрузку 45 мкс, описанную в отчете; точная командная строка исходного длительного прогона в CSV не сохраняется.

```bash
# Сервер 1:
./run_sod.sh 1 3 2400000 2048 --config config.ini --work-us 45 --csv node1.csv
# Сервер 2:
./run_sod.sh 2 3 2400000 2048 --config config.ini --work-us 45 --csv node2.csv
# Сервер 3:
./run_sod.sh 3 3 2400000 2048 --config config.ini --work-us 45 --csv node3.csv
```

Проверить [RESTORE] после завершения. Подключить ноутбук обратно и получить логи:

```bash
./deploy_sod.sh -u USER pull
```

Диагностические режимы на выделенном стенде:

```bash
./run_sod.sh local 3 20000
./run_sod.sh crash
./run_sod.sh fuzz 15
```

## 4. Графики и расчет статистики с Pandas

Pandas — библиотека обработки данных. Pandoc — отдельная программа преобразования документов.

```bash
python3 -m venv .venv
source .venv/bin/activate
pip install pandas numpy matplotlib
python3 plot_sod_results.py node1.csv node2.csv node3.csv --no-show
```

Результат: два PNG с гистограммой и временными рядами. Проверка статистики непосредственно по CSV:

```python
import pandas as pd
for n in (1, 2, 3):
    d = pd.read_csv(f"node{n}.csv")
    t = d["total_us"]
    print(n, len(d), t.mean(), t.median(), t.quantile(.99), t.max(),
          (t > 200).sum(), (t > 250).sum(), (d["complete"] == 0).sum())
```

## 5. Pandoc: создание PDF из Markdown

На Ubuntu/Debian:

```bash
sudo apt install -y pandoc texlive-xetex texlive-lang-cyrillic fonts-dejavu
pandoc --version
```

Перейдите в каталог документов и выполните:

```bash
pandoc PMI_RAW.md -o PMI_RAW.pdf --pdf-engine=xelatex \
  -V mainfont="DejaVu Serif" -V geometry:margin=20mm
pandoc README_RAW.md -o README_RAW.pdf --pdf-engine=xelatex \
  -V mainfont="DejaVu Serif" -V geometry:margin=20mm
```

PDF появятся в текущем каталоге. На Windows можно установить Pandoc и MiKTeX, выбрать шрифт с кириллицей (например, Times New Roman) вместо DejaVu Serif. Сборка PDF не требует запуска сетевых испытаний. Исходные Markdown и PDF добавьте в GitHub вместе с остальными материалами задания 4.


### Резервная сборка, если XeLaTeX недоступен

Скрипт build_raw_pdf.py сначала преобразует Markdown в HTML через Pandoc, затем формирует PDF через ReportLab. В таком режиме не нужен LaTeX.

На Ubuntu/Debian установите Pandoc и шрифт Liberation Serif, затем в активном виртуальном окружении:

```bash
sudo apt install -y pandoc fonts-liberation
pip install reportlab lxml
python3 build_raw_pdf.py PMI_RAW.md
python3 build_raw_pdf.py README_RAW.md
```
