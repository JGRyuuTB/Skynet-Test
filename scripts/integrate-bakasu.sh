#!/usr/bin/env bash
# =====================================================================
#  Integración de BakaSU (root) para el kernel Android17 / Miatoll
#  Uso:   bash scripts/integrate-bakasu.sh source   -> parchea el árbol
#         bash scripts/integrate-bakasu.sh config   -> ajusta out/.config
#  Variables: DEFCONFIG (solo para "source")
# =====================================================================
set -euo pipefail

integrate_source() {
: "${DEFCONFIG:?Falta DEFCONFIG}"
git clone --depth=1 --recurse-submodules https://github.com/Baka-SU/BakaSU.git KernelSU
KSU_KERNEL_DIR=""
for d in KernelSU/kernel KernelSU; do
    [ -f "$d/Kconfig" ] && KSU_KERNEL_DIR="$d" && break
done
[ -n "$KSU_KERNEL_DIR" ] || { echo "::error::Kconfig no encontrado"; exit 1; }
ln -sfn "../$KSU_KERNEL_DIR" drivers/kernelsu
sed -i 's/\$(error You should use BakaSU as a git submodule/\$(warning You should use BakaSU as a git submodule/' "$KSU_KERNEL_DIR/Kbuild" || true
echo 'obj-$(CONFIG_KSU) += kernelsu/' >> drivers/Makefile
grep -q 'source "drivers/kernelsu/Kconfig"' drivers/Kconfig || sed -i '/^endmenu/i source "drivers/kernelsu/Kconfig"' drivers/Kconfig

python3 - <<'PY'
import re
from pathlib import Path

# Hook 1: execveat
p = Path("fs/exec.c"); src = p.read_text(encoding="utf-8")
if "ksu_handle_execveat(&fd" not in src:
    pat = re.compile(r'(static int do_execveat_common\s*\([^)]+\)\s*\n\{)', re.M)
    hook = (r'\1\n#ifdef CONFIG_KSU\n'
            '\textern int ksu_handle_execveat(int *fd, struct filename **filename_ptr,\n'
            '\t\t\t\t       void *argv, void *envp, int *flags);\n'
            '\tksu_handle_execveat(&fd, &filename, &argv, &envp, &flags);\n'
            '#endif\n')
    src2, n = pat.subn(hook, src, count=1)
    if n == 0: raise SystemExit("ERROR: do_execveat_common not found")
    p.write_text(src2, encoding="utf-8"); print("OK: execveat")

# Hook 2: setresuid
p = Path("kernel/sys.c"); src = p.read_text(encoding="utf-8")
if "ksu_handle_setresuid(ruid" not in src:
    pat = re.compile(r'(SYSCALL_DEFINE3\s*\(\s*setresuid\b[^)]*\)\s*\n\{)', re.M)
    hook = (r'\1\n#ifdef CONFIG_KSU\n'
            '\textern int ksu_handle_setresuid(uid_t ruid, uid_t euid, uid_t suid);\n'
            '\tksu_handle_setresuid(ruid, euid, suid);\n'
            '#endif\n')
    src2, n = pat.subn(hook, src, count=1)
    if n == 0: raise SystemExit("ERROR: SYSCALL_DEFINE3(setresuid) not found")
    p.write_text(src2, encoding="utf-8"); print("OK: setresuid")

# Hook 3: faccessat
p = Path("fs/open.c"); src = p.read_text(encoding="utf-8")
if "ksu_handle_faccessat(&dfd" not in src:
    pat = re.compile(r'(SYSCALL_DEFINE3\s*\(\s*faccessat\b[^)]*\)\s*\n\{)', re.M)
    hook = (r'\1\n#ifdef CONFIG_KSU\n'
            '\textern int ksu_handle_faccessat(int *dfd, const char __user **filename_user,\n'
            '\t\t\t\t\tint *mode, int *flags);\n'
            '\tksu_handle_faccessat(&dfd, &filename, &mode, NULL);\n'
            '#endif\n')
    src2, n = pat.subn(hook, src, count=1)
    if n == 0:
        pat2 = re.compile(r'(static long do_faccessat\s*\([^)]+\)\s*\n\{)', re.M)
        src2, n = pat2.subn(hook, src, count=1)
        if n == 0: raise SystemExit("ERROR: faccessat/do_faccessat not found")
    p.write_text(src2, encoding="utf-8"); print("OK: faccessat")

# Hook 4: ksu_handle_stat dentro de newfstatat
p = Path("fs/stat.c"); src = p.read_text(encoding="utf-8")
if "ksu_handle_stat(&dfd" not in src:
    m_sig = re.search(r'SYSCALL_DEFINE4\s*\(\s*newfstatat\b[^)]*\)', src)
    var = "flag"
    if m_sig:
        m_var = re.search(r',\s*int\s*,\s*(\w+)\s*\)', m_sig.group(0))
        if m_var: var = m_var.group(1)
    pat = re.compile(r'(SYSCALL_DEFINE4\s*\(\s*newfstatat\b[^)]*\)\s*\n\{)', re.M)
    hook = (r'\1\n#ifdef CONFIG_KSU\n'
            '\textern int ksu_handle_stat(int *dfd, const char __user **filename_user,\n'
            '\t\t\t\t    int *flags);\n'
            f'\tksu_handle_stat(&dfd, &filename, &{var});\n'
            '#endif\n')
    src2, n = pat.subn(hook, src, count=1)
    if n == 0: print("WARN: newfstatat no encontrado")
    else:
        p.write_text(src2, encoding="utf-8")
        print(f"OK: stat (variable usada: {var})")

# Hook 5: ksu_handle_newfstat_ret
p = Path("fs/stat.c"); src = p.read_text(encoding="utf-8")
if "ksu_handle_newfstat_ret(&fd" not in src:
    pat = re.compile(
        r'(SYSCALL_DEFINE2\s*\(\s*newfstat\s*,[^)]*struct stat __user \*,\s*statbuf\s*\)\s*\n\{.*?'
        r'error = cp_new_stat\(&stat, statbuf\);)',
        re.S
    )
    hook = (r'\1\n#ifdef CONFIG_KSU\n'
            '\textern void ksu_handle_newfstat_ret(unsigned int *fd, struct stat __user **statbuf_ptr);\n'
            '\tksu_handle_newfstat_ret(&fd, &statbuf);\n'
            '#endif\n')
    src2, n = pat.subn(hook, src, count=1)
    if n == 0:
        pat2 = re.compile(r'(SYSCALL_DEFINE2\s*\(\s*newfstat\b.*?\n\{.*?)(\n\s*return error;)', re.S)
        def repl(m): return (m.group(1) + '\n#ifdef CONFIG_KSU\n\textern void ksu_handle_newfstat_ret(unsigned int *fd, struct stat __user **statbuf_ptr);\n\tksu_handle_newfstat_ret(&fd, &statbuf);\n#endif' + m.group(2))
        src2, n = pat2.subn(repl, src, count=1)
        if n == 0: raise SystemExit("ERROR: newfstat not found")
    p.write_text(src2, encoding="utf-8"); print("OK: newfstat_ret")

# Hook 6: ksu_handle_fstat64_ret
p = Path("fs/stat.c"); src = p.read_text(encoding="utf-8")
if "ksu_handle_fstat64_ret(&fd" not in src:
    pat = re.compile(
        r'(SYSCALL_DEFINE2\s*\(\s*fstat64\s*,[^)]*struct stat64 __user \*,\s*statbuf\s*\)\s*\n\{.*?'
        r'error = cp_new_stat64\(&stat, statbuf\);)',
        re.S
    )
    hook = (r'\1\n#ifdef CONFIG_KSU\n'
            '\textern void ksu_handle_fstat64_ret(unsigned long *fd, struct stat64 __user **statbuf_ptr);\n'
            '\tksu_handle_fstat64_ret(&fd, &statbuf);\n'
            '#endif\n')
    src2, n = pat.subn(hook, src, count=1)
    if n == 0:
        pat2 = re.compile(r'(SYSCALL_DEFINE2\s*\(\s*fstat64\b.*?\n\{.*?)(\n\s*return error;)', re.S)
        def repl64(m): return (m.group(1) + '\n#ifdef CONFIG_KSU\n\textern void ksu_handle_fstat64_ret(unsigned long *fd, struct stat64 __user **statbuf_ptr);\n\tksu_handle_fstat64_ret(&fd, &statbuf);\n#endif' + m.group(2))
        src2, n = pat2.subn(repl64, src, count=1)
        if n == 0: raise SystemExit("ERROR: fstat64 not found")
    p.write_text(src2, encoding="utf-8"); print("OK: fstat64_ret")

# Hook 7: ksu_handle_sys_reboot
p = Path("kernel/reboot.c"); src = p.read_text(encoding="utf-8")
if "ksu_handle_sys_reboot(magic1" not in src:
    pat_ext = re.compile(r'(SYSCALL_DEFINE4\s*\(\s*reboot\s*,\s*int\s*,\s*magic1\b)', re.M)
    ext = (r'#ifdef CONFIG_KSU_MANUAL_HOOK\n'
           'extern int ksu_handle_sys_reboot(int magic1, int magic2,\n'
           '                                 unsigned int cmd, void __user **arg);\n'
           '#endif\n\n'
           r'\1')
    src2, n = pat_ext.subn(ext, src, count=1)
    if n == 0: raise SystemExit("ERROR: SYSCALL_DEFINE4(reboot) no encontrado")
    src = src2
    pat_call = re.compile(r'(SYSCALL_DEFINE4\s*\(\s*reboot\b.*?\n\{.*?int\s+ret\s*=\s*0;)', re.S)
    call = (r'\1\n#ifdef CONFIG_KSU_MANUAL_HOOK\n'
            '\tksu_handle_sys_reboot(magic1, magic2, cmd, &arg);\n'
            '#endif')
    src3, n = pat_call.subn(call, src, count=1)
    if n == 0:
        pat_ns = re.compile(r'(\n\s*if\s*\(!ns_capable\([^;]*CAP_SYS_BOOT\)\))', re.S)
        src3, n = pat_ns.subn(r'\n#ifdef CONFIG_KSU_MANUAL_HOOK\n\tksu_handle_sys_reboot(magic1, magic2, cmd, &arg);\n#endif\1', src, count=1)
        if n == 0: raise SystemExit("ERROR: no se encontró punto de inserción para sys_reboot")
    p.write_text(src3, encoding="utf-8")
    print("OK: sys_reboot")
PY

SELINUXFS="security/selinux/selinuxfs.c"
test -f "$SELINUXFS" || { echo "::error::$SELINUXFS no existe"; exit 1; }
sed -i 's/^static ssize_t (\*write_op\[\])/ssize_t (*write_op[])/' "$SELINUXFS" || true
if ! grep -q 'EXPORT_SYMBOL(write_op)' "$SELINUXFS"; then
  printf '\nEXPORT_SYMBOL(write_op);\n' >> "$SELINUXFS"
fi

CFG="arch/arm64/configs/$DEFCONFIG"
test -f "$CFG"
grep -q '^CONFIG_DEBUG_KERNEL=y$' "$CFG" || echo 'CONFIG_DEBUG_KERNEL=y' >> "$CFG"
grep -q '^CONFIG_KALLSYMS=y$' "$CFG" || echo 'CONFIG_KALLSYMS=y' >> "$CFG"
grep -q '^CONFIG_KALLSYMS_ALL=y$' "$CFG" || echo 'CONFIG_KALLSYMS_ALL=y' >> "$CFG"
grep -q '^CONFIG_KSU=y$' "$CFG" || echo 'CONFIG_KSU=y' >> "$CFG"
grep -q '^CONFIG_KSU_MANUAL_HOOK=y$' "$CFG" || echo 'CONFIG_KSU_MANUAL_HOOK=y' >> "$CFG"

for chk in KernelSU/kernel/tools/static_export_check.mk KernelSU/kernel/tools/manual_hook_check.mk; do
  [ -f "$chk" ] && sed -i 's/\$(error You should integrate BakaSU in your kernel\. \.)/\$(warning You should integrate BakaSU in your kernel)/' "$chk" || true
done
}

tweak_config() {
# Se ejecuta después de "make olddefconfig"
sed -i 's/^# CONFIG_KALLSYMS_ALL is not set/CONFIG_KALLSYMS_ALL=y/' out/.config || true
grep -q '^CONFIG_KALLSYMS_ALL=y$' out/.config || echo 'CONFIG_KALLSYMS_ALL=y' >> out/.config
}

case "${1:-source}" in
  source) integrate_source ;;
  config) tweak_config ;;
  *) echo "Uso: $0 [source|config]" >&2; exit 2 ;;
esac
