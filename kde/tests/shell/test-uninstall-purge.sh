#!/usr/bin/env bash
# uninstall.sh --purge cleanup of KDE config written by numi-kde: its two KWin
# rules (and their ids in rules=/Order=) and the [numi-kde] global shortcut
# component - foreign rules and components must stay untouched.
set -uo pipefail

here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
export XDG_CONFIG_HOME="$work"
# No session bus: the D-Bus paths fail and the file fallback is used.
export DBUS_SESSION_BUS_ADDRESS="unix:path=$work/no-bus"

# shellcheck source=SCRIPTDIR/../../../packaging/uninstall.sh
source "$here/../../../packaging/uninstall.sh"

cat > "$work/kwinrulesrc" <<'INI'
[General]
Order=foreign-1,aaaa-main,bbbb-settings
rules=foreign-1,aaaa-main,bbbb-settings

[aaaa-main]
Description=Numi-KDE main window (managed by numi-kde)
above=true

[bbbb-settings]
Description=Numi-KDE settings window (managed by numi-kde)
above=true

[foreign-1]
Description=Firefox picture-in-picture
above=true
INI
cat > "$work/kglobalshortcutsrc" <<'INI'
[kwin]
Window Close=Alt+F4,Alt+F4,Close Window

[numi-kde]
_k_friendly_name=numi-kde
toggle-window=Alt+1,Ctrl+Alt+1,Show / Hide

[plasmashell]
activate application launcher=Meta,Meta,Activate Application Launcher
INI

purge_kwin_rules >/dev/null
purge_global_shortcut >/dev/null

fail=0
expect_absent() { if grep -q -- "$2" "$work/$1"; then echo "  FAIL $1 still has '$2'"; fail=1; else echo "  ok   $1 without '$2'"; fi; }
expect_present() { if grep -qxF -- "$2" "$work/$1"; then echo "  ok   $1 keeps '$2'"; else echo "  FAIL $1 lost '$2'"; fail=1; fi; }

expect_absent kwinrulesrc 'managed by numi-kde'
expect_absent kwinrulesrc 'aaaa-main'
expect_absent kwinrulesrc 'bbbb-settings'
expect_present kwinrulesrc 'rules=foreign-1'
expect_present kwinrulesrc 'Order=foreign-1'
expect_present kwinrulesrc '[foreign-1]'
expect_present kwinrulesrc 'Description=Firefox picture-in-picture'
expect_absent kglobalshortcutsrc '\[numi-kde\]'
expect_absent kglobalshortcutsrc 'toggle-window'
expect_present kglobalshortcutsrc '[kwin]'
expect_present kglobalshortcutsrc '[plasmashell]'
expect_present kglobalshortcutsrc 'activate application launcher=Meta,Meta,Activate Application Launcher'

# Idempotent and harmless without the files.
rm -f "$work/kwinrulesrc" "$work/kglobalshortcutsrc"
if purge_kwin_rules && purge_global_shortcut; then echo "  ok   no config files"; else echo "  FAIL purge without config files"; fail=1; fi

exit $fail
