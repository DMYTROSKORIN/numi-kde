#!/usr/bin/env bash
# Fails when the built RPM is missing a runtime file the app relies on.
# Usage: scripts/check-rpm-contents.sh <numi-kde-*.rpm>
set -euo pipefail

rpm_file="${1:?usage: check-rpm-contents.sh <rpm>}"
[[ -f "$rpm_file" ]] || { echo "no such file: $rpm_file" >&2; exit 1; }

required=(
  /usr/bin/numi-kde
  /usr/libexec/numi-kde-install-update
  /usr/libexec/numi-kde-engine
  /usr/share/applications/online.skorin.numi-kde.desktop
  /usr/share/metainfo/online.skorin.numi-kde.metainfo.xml
  /usr/share/knotifications6/numi-kde.notifyrc
  /usr/share/polkit-1/actions/online.skorin.numi-kde-update.policy
  /etc/pki/rpm-gpg/RPM-GPG-KEY-numi-kde
  /usr/share/kwin/scripts/numi-kde-window-memory/metadata.json
  /usr/share/kwin/scripts/numi-kde-window-memory/contents/code/main.js
  /usr/share/icons/hicolor/16x16/apps/online.skorin.numi-kde.png
  /usr/share/icons/hicolor/22x22/apps/online.skorin.numi-kde.png
  /usr/share/icons/hicolor/32x32/apps/online.skorin.numi-kde.png
  /usr/share/icons/hicolor/48x48/apps/online.skorin.numi-kde.png
  /usr/share/icons/hicolor/64x64/apps/online.skorin.numi-kde.png
  /usr/share/icons/hicolor/128x128/apps/online.skorin.numi-kde.png
  /usr/share/icons/hicolor/256x256/apps/online.skorin.numi-kde.png
)
forbidden=(
  /usr/share/icons/hicolor/scalable/apps/online.skorin.numi-kde.svg
  /usr/share/applications/numi-kde.desktop
)
required_deps=(kf6-kconfig kf6-kdbusaddons kf6-knotifications kf6-qqc2-desktop-style kf6-kdeclarative polkit dnf curl libqalculate)

files=$(rpm -qpl "$rpm_file")
deps=$(rpm -qpR "$rpm_file")
status=0

for f in "${required[@]}"; do
  if grep -qx -- "$f" <<<"$files"; then echo "  ok      $f"; else echo "  MISSING $f"; status=1; fi
done
for f in "${forbidden[@]}"; do
  if grep -qx -- "$f" <<<"$files"; then echo "  UNEXPECTED $f"; status=1; fi
done
for d in "${required_deps[@]}"; do
  if grep -qx -- "$d" <<<"$deps"; then echo "  ok      requires $d"; else echo "  MISSING requires $d"; status=1; fi
done

# The helper must be executable by root only via pkexec, but readable by all (0755).
mode=$(rpm -qp --qf '[%{FILENAMES} %{FILEMODES:perms}\n]' "$rpm_file" | awk '$1=="/usr/libexec/numi-kde-install-update"{print $2}')
if [[ "$mode" == "-rwxr-xr-x" ]]; then echo "  ok      helper mode $mode"; else echo "  BAD helper mode '$mode'"; status=1; fi

# Fedora packaging rules (audit 2026-12-23, kde-compat #1-#3).
# Never depend on Qt private API: it pins the package to one Qt minor release.
if grep -q 'PRIVATE_API' <<<"$deps"; then
  echo "  BAD     requires Qt private API: $(grep PRIVATE_API <<<"$deps" | tr '\n' ' ')"; status=1
else
  echo "  ok      no Qt private API requirement"
fi
release=$(rpm -qp --qf '%{RELEASE}' "$rpm_file")
if [[ "$release" =~ ^[0-9]+\.fc[0-9]+$ ]]; then echo "  ok      release $release"; else echo "  BAD     release '$release' (want N%{?dist})"; status=1; fi
prefixes=$(rpm -qp --qf '%{PREFIXES}' "$rpm_file")
if [[ "$prefixes" == "(none)" ]]; then echo "  ok      not relocatable"; else echo "  BAD     relocatable (Prefix: $prefixes)"; status=1; fi
if rpm -qpL "$rpm_file" 2>/dev/null | grep -qx '/usr/share/licenses/numi-kde/LICENSE'; then
  echo "  ok      %license LICENSE"
else
  echo "  MISSING %license LICENSE"; status=1
fi
# Directories: only our own. System directories belong to filesystem, kwin,
# polkit, hicolor-icon-theme, fedora-gpg-keys...
own_dirs='^/usr/share/(doc|licenses)/numi-kde$|^/usr/share/kwin/scripts/numi-kde-window-memory(/.*)?$'
while read -r path perms; do
  [[ "$perms" == d* ]] || continue
  if [[ "$path" =~ $own_dirs ]]; then echo "  ok      owns $path"; else echo "  BAD     owns system directory $path"; status=1; fi
done < <(rpm -qp --qf '[%{FILENAMES} %{FILEMODES:perms}\n]' "$rpm_file")
# CPack's default %changelog clamped every mtime to 2010.
oldest=$(rpm -qp --qf '[%{FILEMTIMES}\n]' "$rpm_file" | sort -n | head -1)
if (( oldest > 1577836800 )); then echo "  ok      file mtimes"; else echo "  BAD     file mtime $(date -ud "@$oldest" +%F)"; status=1; fi

# Hardening of the shipped binaries (Fedora %build_ldflags equivalent).
if command -v rpm2cpio >/dev/null && command -v cpio >/dev/null && command -v readelf >/dev/null; then
  x=$(mktemp -d)
  rpm2cpio "$rpm_file" | (cd "$x" && cpio -idm --quiet ./usr/bin/numi-kde ./usr/libexec/numi-kde-engine)
  for bin in usr/bin/numi-kde usr/libexec/numi-kde-engine; do
    f="$x/$bin"; problems=()
    # Capture first: `readelf | grep -q` under pipefail fails on SIGPIPE.
    header=$(readelf -h "$f"); segments=$(readelf -lW "$f"); dynamic=$(readelf -d "$f")
    notes=$(readelf -n "$f" 2>/dev/null); dynsyms=$(readelf --dyn-syms -W "$f"); sections=$(readelf -SW "$f")
    [[ "$(awk '/Type:/{print $2}' <<<"$header")" == DYN ]] || problems+=("not PIE")
    grep -q GNU_RELRO <<<"$segments" || problems+=("no RELRO")
    grep -q BIND_NOW <<<"$dynamic" || problems+=("no BIND_NOW (partial RELRO)")
    if [[ "$(uname -m)" == x86_64 ]]; then
      grep -q 'x86 feature: IBT, SHSTK' <<<"$notes" || problems+=("no CET (IBT, SHSTK)")
    fi
    grep -q '__[a-z_]*_chk' <<<"$dynsyms" || problems+=("no FORTIFY (__*_chk)")
    if grep -q '\.symtab' <<<"$sections"; then problems+=("not stripped"); fi
    if (( ${#problems[@]} == 0 )); then echo "  ok      hardened /$bin"; else echo "  BAD     /$bin: ${problems[*]}"; status=1; fi
  done
  rm -rf "$x"
else
  echo "  BAD     rpm2cpio/cpio/readelf missing: cannot check hardening"; status=1
fi

if [[ $status -eq 0 ]]; then echo "RPM contents OK: $(basename "$rpm_file")"; else echo "RPM contents check FAILED" >&2; fi
exit $status
