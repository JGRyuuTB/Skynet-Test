#!/usr/bin/env python3
"""
Resumen legible de los cambios entre dos commits, para el release y Telegram.

Uso:  python3 scripts/changes-summary.py <base> <head> [--html]

En vez de "Add files via upload" muestra:
  - commits con mensaje útil (se ignoran los genéricos de la web de GitHub)
  - archivos cambiados agrupados por área (+/− líneas)
  - opciones del defconfig activadas, desactivadas o cambiadas
"""
import html
import re
import subprocess
import sys

GENERIC = re.compile(
    r"^(add files via upload|update .+|create .+|delete .+|rename .+|"
    r"merge pull request .+|merge branch .+)$",
    re.I,
)

# (prefijo de ruta, nombre del área); el primero que coincide gana
AREAS = [
    ("kernel/sched/cpufreq_", "⚙️ Governors de CPU"),
    ("drivers/cpufreq/", "⚙️ CPUFreq"),
    ("arch/arm64/configs/", "🧾 Defconfig"),
    ("arch/arm64/boot/dts/", "🌳 Device tree"),
    (".github/", "🤖 Workflow"),
    ("scripts/", "🛠️ Scripts"),
    ("anykernel3/", "📦 AnyKernel3"),
    ("fs/erofs/", "💽 EROFS"),
    ("fs/f2fs/", "💽 F2FS"),
    ("fs/", "💽 Sistemas de archivos"),
    ("drivers/scsi/ufs/", "💾 UFS"),
    ("drivers/block/zram/", "🧠 ZRAM"),
    ("mm/", "🧠 Memoria"),
    ("block/", "📀 I/O"),
    ("net/", "🌐 Red"),
    ("kernel/sched/", "🧮 Scheduler"),
    ("kernel/", "🧩 Núcleo"),
    ("drivers/", "🔌 Drivers"),
    ("include/", "📚 Cabeceras"),
]


def git(*args):
    return subprocess.run(["git", *args], capture_output=True, text=True,
                          check=False).stdout


def area_of(path):
    for prefix, name in AREAS:
        if path.startswith(prefix):
            return name
    return "📁 " + (path.split("/", 1)[0] if "/" in path else "Raíz")


def parse_config_line(line):
    line = line.strip()
    m = re.match(r"^(CONFIG_[A-Za-z0-9_]+)=(.*)$", line)
    if m:
        return m.group(1), m.group(2)
    m = re.match(r"^# (CONFIG_[A-Za-z0-9_]+) is not set$", line)
    if m:
        return m.group(1), "n"
    return None


def defconfig_changes(base, head):
    """Devuelve líneas tipo '✅ X', '❌ X', '🔁 X: a → b'."""
    diff = git("diff", "--unified=0", f"{base}..{head}", "--",
               "arch/arm64/configs/")
    old, new = {}, {}
    for raw in diff.splitlines():
        if raw.startswith(("+++", "---")):
            continue
        if raw.startswith("-"):
            kv = parse_config_line(raw[1:])
            if kv:
                old[kv[0]] = kv[1]
        elif raw.startswith("+"):
            kv = parse_config_line(raw[1:])
            if kv:
                new[kv[0]] = kv[1]
    out = []
    for key in sorted(set(old) | set(new)):
        short = key[len("CONFIG_"):]
        a, b = old.get(key), new.get(key)
        if a == b:
            continue
        if b in ("y", "m") and a in (None, "n"):
            out.append(f"✅ {short}")
        elif b in (None, "n") and a in ("y", "m"):
            out.append(f"❌ {short}")
        elif b is None:
            continue  # línea movida/quitada sin cambio de valor conocido
        else:
            out.append(f"🔁 {short}: {a or '—'} → {b}")
    return out


def main():
    if len(sys.argv) < 3:
        print("uso: changes-summary.py <base> <head> [--html]", file=sys.stderr)
        sys.exit(2)
    base, head = sys.argv[1], sys.argv[2]
    as_html = "--html" in sys.argv[3:]
    esc = (lambda s: html.escape(s, quote=False)) if as_html else (lambda s: s)
    bold = (lambda s: f"<b>{s}</b>") if as_html else (lambda s: f"**{s}**")

    commits = [s for s in git("log", "--no-merges", "--format=%s",
                              f"{base}..{head}").splitlines()
               if s.strip() and not GENERIC.match(s.strip())]

    areas = {}
    for line in git("diff", "--numstat", f"{base}..{head}").splitlines():
        parts = line.split("\t")
        if len(parts) != 3:
            continue
        add, rem, path = parts
        add = int(add) if add.isdigit() else 0
        rem = int(rem) if rem.isdigit() else 0
        a = areas.setdefault(area_of(path), {"files": [], "add": 0, "rem": 0})
        a["files"].append(path)
        a["add"] += add
        a["rem"] += rem

    lines = []
    if not areas and not commits:
        print(esc("Sin cambios de código desde el build anterior."))
        return

    if commits:
        lines.append(bold("Commits"))
        for s in commits[:12]:
            lines.append(esc(f"• {s}"))
        if len(commits) > 12:
            lines.append(esc(f"• … y {len(commits) - 12} más"))
        lines.append("")

    if areas:
        lines.append(bold("Archivos cambiados"))
        for name, a in sorted(areas.items(), key=lambda kv: -(kv[1]["add"] + kv[1]["rem"])):
            files = a["files"]
            shown = ", ".join(f.rsplit("/", 1)[-1] for f in files[:3])
            if len(files) > 3:
                shown += f" +{len(files) - 3}"
            lines.append(esc(f"{name}: {shown} (+{a['add']} −{a['rem']})"))
        lines.append("")

    cfg = defconfig_changes(base, head)
    if cfg:
        lines.append(bold("Opciones del kernel"))
        for c in cfg[:20]:
            lines.append(esc(c))
        if len(cfg) > 20:
            lines.append(esc(f"… y {len(cfg) - 20} más"))

    print("\n".join(lines).rstrip())


if __name__ == "__main__":
    main()
