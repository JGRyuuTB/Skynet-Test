#!/usr/bin/env bash
# =====================================================================
#  Descarga el toolchain Clang elegido en $HOME/clang  (debe quedar bin/clang)
#  Variables:  CLANG_CHOICE  (ver catálogo abajo)
#              CLANG_CUSTOM  (solo para "custom")
#              GH_TOKEN      (para leer releases de GitHub con gh)
#  Para añadir uno nuevo: una línea en el "catálogo" + su nombre en "options"
#  del input "clang" del workflow.
# =====================================================================
set -euo pipefail

CLANG_CHOICE="${CLANG_CHOICE:-proton}"
CLANG_CHOICE="${CLANG_CHOICE%% *}"         # "proton (Clang 13)" -> "proton"
CLANG_CUSTOM="${CLANG_CUSTOM:-}"
DEST="$HOME/clang"
WORK="$HOME/clang-dl"
AOSP_REPO="${AOSP_REPO:-https://android.googlesource.com/platform/prebuilts/clang/host/linux-x86}"
ARCHIVE_RE='\.(tar\.(zst|xz|gz|bz2)|tgz)$'
NOT_X64_RE='(aarch64|arm64|darwin|macos|windows|win64|\.sig|\.jsonl|\.sha|\.asc)'

die() { echo "::error::$*"; exit 1; }
rm -rf "$DEST" "$WORK"; mkdir -p "$WORK"

# ── Utilidades ────────────────────────────────────────────────────────
extract_and_link() {                       # $1 = archivo comprimido
  local f="$1" out="$WORK/x" c
  mkdir -p "$out"
  case "$f" in
    *.tar.zst) command -v zstd >/dev/null || sudo apt-get install -y --no-install-recommends zstd >/dev/null
               tar --zstd -xf "$f" -C "$out" ;;
    *.tar.xz)  tar -xJf "$f" -C "$out" ;;
    *.tar.gz|*.tgz) tar -xzf "$f" -C "$out" ;;
    *.tar.bz2) tar -xjf "$f" -C "$out" ;;
    *) die "Formato de archivo no soportado: $f" ;;
  esac
  rm -f "$f"
  c="$(find "$out" -maxdepth 5 \( -type f -o -type l \) -path '*/bin/clang' -print -quit)"
  [ -n "$c" ] || die "No se encontró bin/clang dentro del archivo descargado"
  ln -sfn "$(dirname "$(dirname "$c")")" "$DEST"
}

from_url() {                               # $1 = URL directa a un .tar.*
  local name; name="$(basename "${1%%\?*}")"
  echo "⬇️  $1"
  curl -fL --retry 3 -o "$WORK/$name" "$1" || die "Descarga fallida: $1"
  extract_and_link "$WORK/$name"
}

from_release() {                           # $1=owner/repo $2=regex tag/título $3=regex archivo [$4=excluir]
  local repo="$1" tagre="$2" assre="$3" exc="${4:-$NOT_X64_RE}" line tag name url
  gh api "repos/$repo/releases?per_page=100" > "$WORK/releases.json" \
    || die "No se pudieron leer los releases de $repo"
  line="$(python3 - "$WORK/releases.json" "$tagre" "$assre" "$exc" <<'PY'
import json, re, sys
path, tagre, assre, exc = sys.argv[1:5]
for r in json.load(open(path)):                      # la API devuelve el más nuevo primero
    if r.get("draft"):
        continue
    if not (re.search(tagre, r.get("tag_name") or "") or re.search(tagre, r.get("name") or "")):
        continue
    for a in r.get("assets", []):
        n = a["name"]
        if re.search(assre, n) and not re.search(exc, n, re.I):
            print("%s\t%s\t%s" % (r.get("tag_name"), n, a["browser_download_url"]))
            sys.exit(0)
PY
)"
  [ -n "$line" ] || die "Ningún release de $repo coincide con tag/título '$tagre' y archivo '$assre'"
  IFS=$'\t' read -r tag name url <<<"$line"
  echo "📦 $repo -> release $tag · $name"
  from_url "$url"
}

from_git() {                               # $1=repo $2=ref(opc)
  git clone --depth=1 ${2:+--branch "$2"} "$1" "$DEST" || die "No se pudo clonar $1"
}

from_git_dir() {                           # $1=repo $2=ref(opc) $3=carpeta con bin/
  local src="$WORK/src"
  git clone --depth=1 --filter=blob:none --sparse ${2:+--branch "$2"} "$1" "$src" || die "No se pudo clonar $1"
  git -C "$src" sparse-checkout set "$3"
  [ -d "$src/$3" ] || die "La carpeta '$3' no existe en $1"
  ln -sfn "$src/$3" "$DEST"
}

from_aosp_latest() {                       # clang-r* más reciente de la rama main-kernel
  local ref="main-kernel" src="$WORK/aosp" pick
  git clone --no-checkout --depth=1 --filter=blob:none --single-branch -b "$ref" "$AOSP_REPO" "$src" \
    || die "No se pudo clonar AOSP ($ref)"
  pick="$(git -C "$src" ls-tree --name-only HEAD | grep -E '^clang-r[0-9]+[a-z]*$' | sort -V | tail -n 1 || true)"
  [ -n "$pick" ] || die "No hay carpetas clang-r* en $ref"
  echo "🤖 AOSP $ref -> $pick"
  git -C "$src" sparse-checkout set "$pick"
  git -C "$src" checkout "$ref" >/dev/null 2>&1 || git -C "$src" checkout >/dev/null
  ln -sfn "$src/$pick" "$DEST"
}

# ── Catálogo ──────────────────────────────────────────────────────────
case "$CLANG_CHOICE" in
  proton)      from_git "https://github.com/kdrag0n/proton-clang" ;;                              # Proton 13
  aosp-12)     from_git "https://github.com/LineageOS/android_prebuilts_clang_kernel_linux-x86_clang-r416183b" "lineage-20.0" ;;
  aosp-14)     from_git_dir "$AOSP_REPO" "master-kernel-build-2022" "clang-r450784d" ;;
  aosp-latest) from_aosp_latest ;;                                                               # AOSP oficial, la más nueva
  android-22)  from_release "Neebe3289/aosp-clang"        '(^| )22\.'   "$ARCHIVE_RE" ;;        # Android Clang 22.x
  android-23)  from_release "Neebe3289/aosp-clang"        '(^| )23\.'   "$ARCHIVE_RE" ;;        # Android Clang 23.x
  one4lots)    from_release "One4Lots/Android-Clang"      '.'           "$ARCHIVE_RE" ;;        # Android Clang más reciente
  llvm-22)     from_release "llvm/llvm-project"           '^llvmorg-22\.1\.[0-9]+$' '^LLVM-.*Linux-X64\.tar\.(xz|zst)$' ;;
  llvm-23)     from_release "llvm/llvm-project"           '^llvmorg-23\.1\.[0-9]+$' '^LLVM-.*Linux-X64\.tar\.(xz|zst)$' ;;
  neutron)     from_release "Neutron-Toolchains/clang-build-catalogue" '.' "$ARCHIVE_RE" ;;     # Neutron (24 git)
  zyc)         from_release "ZyCromerZ/Clang"             '.'           "$ARCHIVE_RE" ;;        # ZyC (la más reciente)
  custom)
    [ -n "$CLANG_CUSTOM" ] || die "clang=custom requiere rellenar clang_custom"
    SPEC="$CLANG_CUSTOM"; C_REF=""; C_SUB=""
    case "$SPEC" in
      http://*.tar.*|https://*.tar.*|http://*.tgz|https://*.tgz) from_url "$SPEC" ;;            # enlace directo a un archivo
      *)
        case "$SPEC" in *"#"*) C_SUB="${SPEC#*#}"; SPEC="${SPEC%%#*}" ;; esac
        case "$SPEC" in *"@"*) C_REF="${SPEC#*@}"; SPEC="${SPEC%%@*}" ;; esac
        case "$SPEC" in http://*|https://*|file://*) REPO="$SPEC" ;; *) REPO="https://github.com/$SPEC" ;; esac
        echo "🧩 custom -> $REPO ${C_REF:+(ref: $C_REF)} ${C_SUB:+[carpeta: $C_SUB]}"
        if [ -n "$C_SUB" ]; then from_git_dir "$REPO" "$C_REF" "$C_SUB"; else from_git "$REPO" "$C_REF"; fi ;;
    esac ;;
  *) die "Clang desconocido: $CLANG_CHOICE" ;;
esac

# ── Verificación ──────────────────────────────────────────────────────
[ -x "$DEST/bin/clang" ] || die "No existe bin/clang en el toolchain (revisa la ref/carpeta)"
missing=""
for t in ld.lld llvm-ar llvm-nm llvm-objcopy llvm-objdump llvm-strip; do
  [ -e "$DEST/bin/$t" ] || missing="$missing $t"
done
[ -z "$missing" ] || die "Al toolchain le faltan binarios:$missing"
echo "✅ $CLANG_CHOICE listo:"; "$DEST/bin/clang" --version | sed -n '1p'
