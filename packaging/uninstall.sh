#!/usr/bin/env bash
set -euo pipefail

PACKAGE_NAME="numi-kde"
PURGE=0

usage() {
  cat <<EOF
Usage: uninstall.sh [OPTIONS]

Remove numi-kde using the system package manager (Fedora / RPM-based only).
User settings and history are preserved by default.

Options:
  --purge    Also remove the imported signing key, user configuration (~/.config/numi-kde,
             ~/.local/share/numi-kde, ~/.cache/numi-kde), the app's KWin rules and its global
             shortcut entry after explicit confirmation
  --help     Show this message
EOF
}

log()  { printf '  %s\n' "$*"; }
step() { printf '\n\033[1m==> %s\033[0m\n' "$*"; }
die()  { printf '\033[31merror:\033[0m %s\n' "$*" >&2; exit 1; }

# Removes INI groups (KConfig files) by name and drops them from the
# comma-separated rules=/Order= lists of [General] (kwinrulesrc format).
drop_config_groups() { # file group...
  local file=$1; shift
  [[ -f "$file" && $# -gt 0 ]] || return 0
  local ids tmp
  ids=$(IFS=,; printf '%s' "$*")
  tmp=$(mktemp "${file}.XXXXXX")
  awk -v ids="$ids" '
    BEGIN { n = split(ids, a, ","); for (i = 1; i <= n; i++) drop[a[i]] = 1 }
    /^\[/ { grp = substr($0, 2, length($0) - 2); skip = (grp in drop) }
    skip { next }
    grp == "General" && /^(rules|Order)=/ {
      eq = index($0, "="); m = split(substr($0, eq + 1), b, ","); out = ""
      for (i = 1; i <= m; i++) if (!(b[i] in drop)) out = out (out == "" ? "" : ",") b[i]
      print substr($0, 1, eq) out; next
    }
    { print }
  ' "$file" > "$tmp" && mv "$tmp" "$file"
}

# KWin rules written by numi-kde (keep-above / skip-taskbar for its windows).
purge_kwin_rules() {
  local file="${XDG_CONFIG_HOME:-$HOME/.config}/kwinrulesrc"
  [[ -f "$file" ]] || return 0
  local groups=()
  mapfile -t groups < <(awk '/^\[/ { g = substr($0, 2, length($0) - 2) }
                              /^Description=.*\(managed by numi-kde\)$/ { print g }' "$file")
  [[ ${#groups[@]} -gt 0 ]] || return 0
  drop_config_groups "$file" "${groups[@]}"
  log "removed ${#groups[@]} KWin rule(s)"
  if command -v gdbus >/dev/null 2>&1; then
    gdbus call --session --dest org.kde.KWin --object-path /KWin --method org.kde.KWin.reconfigure >/dev/null 2>&1 || true
  fi
}

# The [numi-kde] component in kglobalshortcutsrc. kglobalaccel (inside KWin)
# owns the file while it runs, so ask it first; edit the file otherwise.
purge_global_shortcut() {
  if command -v gdbus >/dev/null 2>&1 \
     && gdbus call --session --dest org.kde.kglobalaccel --object-path /kglobalaccel \
          --method org.kde.KGlobalAccel.unregister numi-kde toggle-window >/dev/null 2>&1; then
    log "global shortcut unregistered"
    return 0
  fi
  drop_config_groups "${XDG_CONFIG_HOME:-$HOME/.config}/kglobalshortcutsrc" numi-kde
}

# Sourced by kde/tests/shell/test-uninstall-purge.sh: functions only.
if [[ -n "${BASH_SOURCE[0]:-}" && "${BASH_SOURCE[0]}" != "$0" ]]; then return 0; fi

for arg in "$@"; do
  case "$arg" in
    --purge) PURGE=1 ;;
    --help)  usage; exit 0 ;;
    *) die "unknown option: $arg" ;;
  esac
done

# ── Distro detection ─────────────────────────────────────────────────────────
if [[ ! -f /etc/os-release ]]; then
  die "/etc/os-release not found — unsupported OS"
fi
# shellcheck source=/dev/null
source /etc/os-release

case "${ID:-}" in
  fedora)
    PKG_MGR="dnf"
    ;;
  *)
    die "unsupported distribution: ${ID:-unknown}.
numi-kde ships RPM packages for Fedora only.
On other distributions, remove the binary you built manually."
    ;;
esac

# ── Check whether installed ───────────────────────────────────────────────────
step "Checking installation"
if ! rpm -q "$PACKAGE_NAME" &>/dev/null; then
  die "$PACKAGE_NAME is not installed"
fi
INSTALLED_VERSION=$(rpm -q --qf '%{VERSION}' "$PACKAGE_NAME")
log "found: $PACKAGE_NAME $INSTALLED_VERSION"

# ── Remove ────────────────────────────────────────────────────────────────────
step "Removing"
sudo "$PKG_MGR" remove -y "$PACKAGE_NAME"
log "package removed"

# ── Purge user data (optional) ────────────────────────────────────────────────
if [[ "$PURGE" -eq 1 ]]; then
  step "Purging user data"
  printf '\033[33mThis will permanently delete your numi-kde settings and history.\033[0m\n'
  read -r -p 'Type YES to confirm: ' confirm
  if [[ "$confirm" == "YES" ]]; then
    rm -rf \
      "${XDG_CONFIG_HOME:-$HOME/.config}/numi-kde" \
      "${XDG_DATA_HOME:-$HOME/.local/share}/numi-kde" \
      "${XDG_CACHE_HOME:-$HOME/.cache}/numi-kde" \
      "${XDG_CONFIG_HOME:-$HOME/.config}/autostart/online.skorin.numi-kde.desktop" \
      "${XDG_CONFIG_HOME:-$HOME/.config}/autostart/numi-kde.desktop"
    purge_kwin_rules
    purge_global_shortcut
    # The release signing key imported by install.sh / the update helper.
    while IFS= read -r key; do
      [[ -n "$key" ]] || continue
      sudo rpm -e "$key" && log "removed signing key $key"
    done < <(rpm -q gpg-pubkey --qf '%{NAME}-%{VERSION}-%{RELEASE}\n' 2>/dev/null | grep -i '411c68b856cec16e' || true)
    log "user data removed"
  else
    log "purge cancelled — user data preserved"
  fi
fi

printf '\n\033[32mnumi-kde uninstalled.\033[0m\n'
if [[ "$PURGE" -eq 0 ]]; then
  printf 'User settings and history have been preserved.\n'
fi
