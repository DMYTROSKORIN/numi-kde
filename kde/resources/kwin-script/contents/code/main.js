// Numi-KDE window memory — KWin script.
//
// On Wayland a client cannot position its own window and KWin's "Remember
// position" rule is only persisted for X11 windows. This script bridges the
// gap: it reports the geometry of Numi-KDE windows to the running app over
// D-Bus whenever the user finishes moving them, and asks the app for the last
// saved geometry when a Numi-KDE window appears.
//
// The app side is `WindowMemory` (kde/src/windowmemory.cpp), exported at
// online.skorin.numi-kde /WindowMemory.

const APP_ID = "online.skorin.numi-kde";
const SERVICE = "online.skorin.numi-kde";
const PATH = "/WindowMemory";
const IFACE = "online.skorin.numi_kde.WindowMemory";

function isOurs(w) {
    return w && String(w.resourceClass) === APP_ID && w.normalWindow;
}

function remember(w) {
    if (!isOurs(w) || w.move || w.resize) return;
    const g = w.frameGeometry;
    callDBus(SERVICE, PATH, IFACE, "rememberGeometry", String(w.caption),
             Math.round(g.x), Math.round(g.y), Math.round(g.width), Math.round(g.height));
}

// KWin may put the window back to its own placement right after we move it:
// a configure that was already on its way to the client carries the old
// position (seen with KWin 6.8). So the saved position is held for a short
// time after the window appears, and re-applied if KWin moves it away.
const HOLD_MS = 1500;
const HOLD_MAX_MOVES = 8;

function restore(w) {
    const shownAt = Date.now();
    callDBus(SERVICE, PATH, IFACE, "savedGeometry", String(w.caption), function (reply) {
        // reply: "x,y" or "" when nothing is saved yet
        const parts = String(reply).split(",");
        if (parts.length < 2) return;
        const x = parseInt(parts[0], 10), y = parseInt(parts[1], 10);
        if (isNaN(x) || isNaN(y)) return;
        const screen = workspace.virtualScreenGeometry;
        let moves = 0;
        let holding = true;
        function place() {
            const g = w.frameGeometry;
            if (Math.round(g.x) === x && Math.round(g.y) === y) return;
            // Never restore to a place that is no longer on any screen.
            if (x < screen.x || y < screen.y
                    || x + Math.min(g.width, 64) > screen.x + screen.width
                    || y + Math.min(g.height, 64) > screen.y + screen.height) return;
            moves++;
            w.frameGeometry = { x: x, y: y, width: g.width, height: g.height };
        }
        function release() {
            if (!holding) return;
            holding = false;
            w.frameGeometryChanged.disconnect(onGeometry);
        }
        function onGeometry() {
            // The user's own move ends the hold at once.
            if (w.move || w.resize || moves >= HOLD_MAX_MOVES || Date.now() - shownAt > HOLD_MS) {
                release();
                return;
            }
            place();
        }
        w.frameGeometryChanged.connect(onGeometry);
        w.interactiveMoveResizeStarted.connect(release);
        w.closed.connect(release);
        place();
    });
}

function track(w) {
    if (!isOurs(w)) return;
    restore(w);
    w.interactiveMoveResizeFinished.connect(function () { remember(w); });
    // Hiding the window (Esc, hotkey, ×) destroys the Wayland toplevel: save on the way out too.
    w.closed.connect(function () { remember(w); });
}

workspace.windowList().forEach(track);
workspace.windowAdded.connect(track);
