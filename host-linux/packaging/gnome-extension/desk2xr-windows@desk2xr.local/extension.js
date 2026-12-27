import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import Meta from 'gi://Meta';
import Shell from 'gi://Shell';
import {Extension} from 'resource:///org/gnome/shell/extensions/extension.js';

const BUS_NAME = 'io.github.torch_katsuragi.Desk2XR.ShellBridge';
const OBJ_PATH = '/io/github/torch_katsuragi/Desk2XR/ShellBridge';

const IFACE_XML = `
<node>
  <interface name="${BUS_NAME}">
    <method name="ListWindows">
      <arg type="s" direction="out" name="json"/>
    </method>
    <method name="ActivateWindow">
      <arg type="t" direction="in" name="window_id"/>
      <arg type="b" direction="out" name="ok"/>
    </method>
    <method name="CloseWindow">
      <arg type="t" direction="in" name="window_id"/>
      <arg type="b" direction="out" name="ok"/>
    </method>
    <method name="ResizeWindow">
      <arg type="t" direction="in" name="window_id"/>
      <arg type="i" direction="in" name="width"/>
      <arg type="i" direction="in" name="height"/>
      <arg type="b" direction="out" name="ok"/>
      <arg type="i" direction="out" name="applied_width"/>
      <arg type="i" direction="out" name="applied_height"/>
    </method>
  </interface>
</node>
`;

function findMetaWindowById(targetId) {
    const numId = BigInt(targetId);
    const actors = global.get_window_actors();
    for (const actor of actors) {
        const w = actor.get_meta_window();
        if (!w) continue;
        if (BigInt(w.get_id()) === numId) {
            return w;
        }
    }
    return null;
}

class ShellBridgeService {
    ListWindows() {
        const tracker = Shell.WindowTracker.get_default();
        const focusedWin = global.display.get_focus_window();
        const focusedId = focusedWin ? focusedWin.get_id() : 0;
        const actors = global.get_window_actors();
        const windows = [];
        let fgWinIdStr = '';

        for (const actor of actors) {
            const w = actor.get_meta_window();
            if (!w) continue;
            const wt = w.get_window_type();
            if (wt !== Meta.WindowType.NORMAL && wt !== Meta.WindowType.DIALOG) continue;
            const rect = w.get_frame_rect();
            const buf = (typeof w.get_buffer_rect === 'function') ? w.get_buffer_rect() : rect;
            if (w.is_skip_taskbar() && (rect.width < 120 || rect.height < 80)) continue;
            const wmClass = (w.get_wm_class() || '').toString();
            const title = (w.get_title() || '').toString();
            if (wmClass.toLowerCase().includes('desk2xr') && title.toLowerCase().includes('blackout')) {
                continue;
            }
            const wid = w.get_id();
            const idStr = `win_${wid}`;
            const app = tracker ? tracker.get_window_app(w) : null;
            const desktopId = app ? (app.get_id() || '').toString() : '';
            const appName = app ? (app.get_name() || '').toString() : '';
            const isFocused = (focusedId !== 0 && wid === focusedId);
            if (isFocused) {
                fgWinIdStr = idStr;
            }
            const csdLeft = Math.max(0, Math.round(rect.x - buf.x));
            const csdTop = Math.max(0, Math.round(rect.y - buf.y));
            const csdRight = Math.max(0, Math.round((buf.x + buf.width) - (rect.x + rect.width)));
            const csdBottom = Math.max(0, Math.round((buf.y + buf.height) - (rect.y + rect.height)));
            windows.push({
                id: idStr,
                window_id: wid,
                title: title || appName || wmClass || 'Window',
                process: wmClass || appName || '',
                desktop_id: desktopId,
                x: Math.round(rect.x),
                y: Math.round(rect.y),
                width: Math.max(0, Math.round(rect.width)),
                height: Math.max(0, Math.round(rect.height)),
                csd_left: csdLeft,
                csd_top: csdTop,
                csd_right: csdRight,
                csd_bottom: csdBottom,
                buf_width: Math.max(0, Math.round(buf.width)),
                buf_height: Math.max(0, Math.round(buf.height)),
                minimized: Boolean(w.minimized),
                resizable: Boolean(w.allows_resize() || w.get_maximized() !== 0),
                focused: isFocused,
            });
        }

        if (!fgWinIdStr && windows.length > 0) {
            const vis = windows.find(x => !x.minimized) || windows[0];
            fgWinIdStr = vis.id;
        }
        return JSON.stringify({
            foreground_window_id: fgWinIdStr,
            windows,
        });
    }

    ActivateWindow(windowId) {
        const w = findMetaWindowById(windowId);
        if (!w) return false;
        const ts = global.get_current_time();
        if (w.minimized) {
            w.unminimize();
        }
        const ws = w.get_workspace();
        if (ws && ws !== global.workspace_manager.get_active_workspace()) {
            ws.activate(ts);
        }
        w.activate(ts);
        return true;
    }

    CloseWindow(windowId) {
        const w = findMetaWindowById(windowId);
        if (!w) return false;
        w.delete(global.get_current_time());
        return true;
    }

    ResizeWindow(windowId, width, height) {
        const w = findMetaWindowById(windowId);
        if (!w) return [false, 0, 0];
        const targetW = Math.max(320, Math.min(3840, width | 0));
        const targetH = Math.max(240, Math.min(2160, height | 0));
        const wasMax = w.get_maximized();
        if (!w.allows_resize() && wasMax === 0) {
            const cur = w.get_frame_rect();
            return [true, Math.round(cur.width), Math.round(cur.height)];
        }
        if (wasMax !== 0) {
            w.unmaximize(Meta.MaximizeFlags.BOTH);
        }
        const work = (typeof w.get_work_area_current_monitor === 'function')
            ? w.get_work_area_current_monitor()
            : null;
        let tw = targetW;
        let th = targetH;
        const r = w.get_frame_rect();
        let nx = Math.round(r.x);
        let ny = Math.round(r.y);
        if (work && work.width >= 320 && work.height >= 240) {
            if (tw > work.width || th > work.height) {
                const down = Math.min(work.width / tw, work.height / th);
                tw = Math.max(320, Math.min(work.width, Math.round(tw * down)));
                th = Math.max(240, Math.min(work.height, Math.round(th * down)));
            }
            const maxX = Math.max(work.x, work.x + work.width - tw);
            const maxY = Math.max(work.y, work.y + work.height - th);
            nx = Math.max(work.x, Math.min(maxX, nx));
            ny = Math.max(work.y, Math.min(maxY, ny));
        }
        w.move_resize_frame(true, nx, ny, tw, th);
        const after = w.get_frame_rect();
        return [true, Math.round(after.width), Math.round(after.height)];
    }
}

export default class Desk2XRWindowBridgeExtension extends Extension {
    enable() {
        this._service = new ShellBridgeService();
        this._dbus = Gio.DBusExportedObject.wrapJSObject(IFACE_XML, this._service);
        this._dbus.export(Gio.DBus.session, OBJ_PATH);
        this._ownerId = Gio.bus_own_name(
            Gio.BusType.SESSION,
            BUS_NAME,
            Gio.BusNameOwnerFlags.REPLACE,
            null,
            null,
            null
        );
    }

    disable() {
        if (this._ownerId) {
            Gio.bus_unown_name(this._ownerId);
            this._ownerId = 0;
        }
        if (this._dbus) {
            this._dbus.unexport();
            this._dbus = null;
        }
        this._service = null;
    }
}
