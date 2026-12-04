"""
Phone Apps -- drop an .ipa on the window and it is installed on the phone (phoneapps.py does the work).

Finds the phone by itself (sweetd over the USB link, else Wi-Fi), lists the apps installed from here,
removes them, and whenever the phone comes back (a restart, a new kernel or system) registers again
any app LaunchServices has lost -- the part of installd's job nothing on the phone does.
Run with pythonw (no console): the Start menu / desktop shortcut does that.
"""
import ctypes
import os
import queue
import sys
import threading
import time
import tkinter as tk
import traceback
from ctypes import wintypes
from tkinter import filedialog, messagebox, ttk

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import phoneapps  # noqa: E402

LOG_FILE = os.path.join(os.environ.get('LOCALAPPDATA') or os.path.expanduser('~'), 'PhoneApps.log')
POLL_MS = 4000


# --- files dropped from Explorer (Win32 WM_DROPFILES; Tk has no drop of its own) ----------------------
def hook_drop(widget, callback):
    user32, shell32 = ctypes.windll.user32, ctypes.windll.shell32
    WNDPROC = ctypes.WINFUNCTYPE(ctypes.c_ssize_t, wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM)
    user32.SetWindowLongPtrW.restype = ctypes.c_void_p
    user32.SetWindowLongPtrW.argtypes = [wintypes.HWND, ctypes.c_int, ctypes.c_void_p]
    user32.CallWindowProcW.restype = ctypes.c_ssize_t
    user32.CallWindowProcW.argtypes = [ctypes.c_void_p, wintypes.HWND, wintypes.UINT, wintypes.WPARAM,
                                       wintypes.LPARAM]
    shell32.DragQueryFileW.restype = wintypes.UINT
    shell32.DragQueryFileW.argtypes = [ctypes.c_void_p, wintypes.UINT, wintypes.LPWSTR, wintypes.UINT]
    shell32.DragFinish.argtypes = [ctypes.c_void_p]
    shell32.DragAcceptFiles.argtypes = [wintypes.HWND, wintypes.BOOL]
    hwnd = widget.winfo_id()
    state = {}

    def proc(h, msg, wp, lp):
        if msg == 0x0233:                                   # WM_DROPFILES
            n = shell32.DragQueryFileW(wp, 0xFFFFFFFF, None, 0)
            files = []
            for i in range(n):
                size = shell32.DragQueryFileW(wp, i, None, 0) + 1
                buf = ctypes.create_unicode_buffer(size)
                shell32.DragQueryFileW(wp, i, buf, size)
                files.append(buf.value)
            shell32.DragFinish(wp)
            callback(files)
            return 0
        return user32.CallWindowProcW(state['old'], h, msg, wp, lp)

    state['proc'] = WNDPROC(proc)                           # kept alive with the widget
    state['old'] = user32.SetWindowLongPtrW(hwnd, -4, ctypes.cast(state['proc'], ctypes.c_void_p))
    shell32.DragAcceptFiles(hwnd, True)
    widget._drop_hook = state


class App:
    def __init__(self, root):
        self.root = root
        self.phone = None
        self.jobs = queue.Queue()           # run one at a time by the worker: everything that talks to the phone
        self.ui = queue.Queue()             # back to the Tk thread
        self.busy = False
        root.title('Phone Apps')
        root.geometry('760x560')
        root.minsize(560, 420)
        self._build()
        threading.Thread(target=self._worker, daemon=True).start()
        root.after(100, self._pump)
        root.after(200, self._poll)
        self.log(f'looking for the phone (sweetd at {", ".join(phoneapps.HOSTS)})')

    # --- layout ---------------------------------------------------------------------------------
    def _build(self):
        r = self.root
        style = ttk.Style(r)
        if 'vista' in style.theme_names():
            style.theme_use('vista')
        style.configure('Treeview', rowheight=26)

        top = ttk.Frame(r, padding=(12, 10, 12, 4))
        top.pack(fill='x')
        self.dot = tk.Canvas(top, width=14, height=14, highlightthickness=0)
        self.dot.pack(side='left')
        self.dot_id = self.dot.create_oval(2, 2, 12, 12, fill='#b0b0b0', outline='')
        self.status = ttk.Label(top, text='Looking for the phone…', font=('Segoe UI', 10, 'bold'))
        self.status.pack(side='left', padx=8)

        self.drop = tk.Canvas(r, height=110, highlightthickness=0, bg='#f6f7f9', cursor='hand2')
        self.drop.pack(fill='x', padx=12, pady=6)
        self.drop.bind('<Configure>', self._draw_drop)
        self.drop.bind('<Button-1>', lambda e: self._choose())

        prog = ttk.Frame(r, padding=(12, 0))
        prog.pack(fill='x')
        self.step = ttk.Label(prog, text='')
        self.step.pack(side='left')
        self.bar = ttk.Progressbar(prog, length=220, mode='determinate')
        self.bar.pack(side='right')

        mid = ttk.Frame(r, padding=(12, 6))
        mid.pack(fill='both', expand=True)
        cols = ('name', 'version', 'bid', 'state')
        self.tree = ttk.Treeview(mid, columns=cols, show='headings', selectmode='browse', height=6)
        for c, t, w in (('name', 'App', 180), ('version', 'Version', 80), ('bid', 'Bundle ID', 260),
                        ('state', 'On the phone', 150)):
            self.tree.heading(c, text=t)
            self.tree.column(c, width=w, anchor='w')
        self.tree.pack(side='left', fill='both', expand=True)
        sb = ttk.Scrollbar(mid, orient='vertical', command=self.tree.yview)
        sb.pack(side='left', fill='y')
        self.tree.configure(yscrollcommand=sb.set)

        btns = ttk.Frame(r, padding=(12, 0, 12, 6))
        btns.pack(fill='x')
        self.b_remove = ttk.Button(btns, text='Remove…', command=self._remove)
        self.b_remove.pack(side='left')
        self.b_repair = ttk.Button(btns, text='Repair all', command=lambda: self.enqueue('repair'))
        self.b_repair.pack(side='left', padx=6)
        self.b_refresh = ttk.Button(btns, text='Refresh', command=lambda: self.enqueue('list'))
        self.b_refresh.pack(side='left')
        ttk.Button(btns, text='Add .ipa…', command=self._choose).pack(side='right')

        logf = ttk.Frame(r, padding=(12, 0, 12, 10))
        logf.pack(fill='x')
        self.logbox = tk.Text(logf, height=7, wrap='word', font=('Consolas', 9), bg='#fbfbfb', relief='flat',
                              state='disabled')
        self.logbox.pack(fill='x')
        self._connected(False)
        try:
            hook_drop(r, self._dropped)
            hook_drop(self.drop, self._dropped)
            hook_drop(self.tree, self._dropped)
        except Exception as e:                              # (not Windows, or no shell32: the button still works)
            self.log(f'drag and drop unavailable: {e}')

    def _draw_drop(self, _e=None):
        c = self.drop
        c.delete('all')
        w, h = c.winfo_width(), c.winfo_height()
        c.create_rectangle(6, 6, w - 6, h - 6, dash=(6, 4), outline='#8a93a3', width=2)
        c.create_text(w / 2, h / 2 - 10, text='Drop .ipa files here', font=('Segoe UI', 14, 'bold'), fill='#39404d')
        c.create_text(w / 2, h / 2 + 16, text='or click to choose — installed on the phone, no signing service',
                      font=('Segoe UI', 9), fill='#6b7280')

    # --- the Tk side ----------------------------------------------------------------------------
    def log(self, msg):
        line = time.strftime('%H:%M:%S ') + msg
        try:
            with open(LOG_FILE, 'a', encoding='utf-8') as f:
                f.write(time.strftime('%Y-%m-%d ') + line + '\n')
        except OSError:
            pass
        if threading.current_thread() is threading.main_thread():
            self.logbox.configure(state='normal')
            self.logbox.insert('end', line + '\n')
            self.logbox.see('end')
            self.logbox.configure(state='disabled')
        else:
            self.ui.put(('log', line))

    def _pump(self):
        try:
            while True:
                kind, val = self.ui.get_nowait()
                if kind == 'log':
                    self.logbox.configure(state='normal')
                    self.logbox.insert('end', val + '\n')
                    self.logbox.see('end')
                    self.logbox.configure(state='disabled')
                elif kind == 'connected':
                    self._connected(val)
                elif kind == 'apps':
                    self._show_apps(val)
                elif kind == 'step':
                    self.step.configure(text=val)
                elif kind == 'progress':
                    self.bar.configure(value=val)
                elif kind == 'error':
                    messagebox.showerror('Phone Apps', val, parent=self.root)
                elif kind == 'busy':
                    self.busy = val
                    self.root.configure(cursor='watch' if val else '')
        except queue.Empty:
            pass
        self.root.after(100, self._pump)

    def _connected(self, phone):
        on = bool(phone)
        self.dot.itemconfigure(self.dot_id, fill='#2fb344' if on else '#b0b0b0')
        if on:
            via = 'USB' if phone.host.startswith('192.168.7.') else 'Wi-Fi'
            self.status.configure(text=f'Phone connected — {via} {phone.host} · Darwin 27 ({phone.osrelease})')
        else:
            self.status.configure(text='Looking for the phone… (USB cable, or the same Wi-Fi)')
            self.tree.delete(*self.tree.get_children())
        for b in (self.b_remove, self.b_repair, self.b_refresh):
            b.state(['!disabled'] if on else ['disabled'])

    def _show_apps(self, apps):
        self.tree.delete(*self.tree.get_children())
        for a in sorted(apps, key=lambda a: a['name'].lower()):
            self.tree.insert('', 'end', iid=a['bid'], values=(
                a['name'], a['version'], a['bid'], 'On the home screen' if a['installed'] else 'Not registered'))

    def _poll(self):
        if self.jobs.empty() and not self.busy:
            self.enqueue('poll')
        self.root.after(POLL_MS, self._poll)

    def _dropped(self, files):
        ipas = [f for f in files if f.lower().endswith('.ipa')]
        for f in files:
            if f not in ipas:
                self.log(f'not an .ipa, left alone: {os.path.basename(f)}')
        for f in ipas:
            self.enqueue('install', f)

    def _choose(self):
        files = filedialog.askopenfilenames(parent=self.root, title='Apps to install on the phone',
                                            filetypes=[('iOS apps', '*.ipa'), ('All files', '*.*')])
        if files:
            self._dropped(list(files))

    def _remove(self):
        sel = self.tree.selection()
        if not sel:
            messagebox.showinfo('Phone Apps', 'Choose an app in the list first.', parent=self.root)
            return
        name = self.tree.set(sel[0], 'name')
        if messagebox.askyesno('Phone Apps', f'Remove {name} from the phone?\n\n'
                               f'Its data on the phone (documents, settings) goes with it.',
                               icon='warning', parent=self.root):
            self.enqueue('remove', sel[0])

    def enqueue(self, kind, arg=None):
        if kind == 'install':
            self.log(f'queued {os.path.basename(arg)}')
        self.jobs.put((kind, arg))

    # --- the worker: one job at a time, everything that talks to the phone ------------------------
    def _worker(self):
        while True:
            kind, arg = self.jobs.get()
            if kind != 'poll':
                self.ui.put(('busy', True))
            try:
                getattr(self, '_job_' + kind)(arg)
            except Exception as e:
                detail = str(e) if isinstance(e, phoneapps.PhoneError) else traceback.format_exc()
                self.log(f'{kind} failed: {detail}')
                if kind != 'poll':
                    self.ui.put(('error', f'{kind.capitalize()} failed:\n\n{str(e)[:1200]}'))
                if not isinstance(e, phoneapps.PhoneError):
                    self._lost()
            finally:
                if kind != 'poll':
                    self.ui.put(('busy', False))
                    self.ui.put(('step', ''))
                    self.ui.put(('progress', 0))

    def _lost(self):
        if self.phone is not None:
            self.log('phone gone')
        self.phone = None
        self.ui.put(('connected', None))

    def _need_phone(self):
        if self.phone is None:
            self._job_poll(None)
        if self.phone is None:
            raise phoneapps.PhoneError('the phone is not connected')
        return self.phone

    def _job_poll(self, _):
        if self.phone is not None:
            if not phoneapps.reachable(self.phone.host):
                self._lost()
            return
        p = phoneapps.connect()
        if p is None:
            return
        self.phone = p
        self.log(f'phone found at {p.host} (Darwin {p.osrelease})')
        self.ui.put(('connected', p))
        # what LaunchServices lost since we last saw it (a new system rebuilds its database) comes back now
        apps = p.apps()
        missing = [a for a in apps if not a['installed']]
        if missing:
            self.log('registering again: ' + ', '.join(a['name'] for a in missing))
            self.ui.put(('step', 'Registering apps again…'))
            try:
                apps, _ = p.repair()
            finally:
                self.ui.put(('step', ''))
            still = [a['name'] for a in apps if not a['installed']]
            self.log('still not registered: ' + ', '.join(still) if still else 'all apps registered')
        self.log(f'{len(apps)} app{"s" if len(apps) != 1 else ""} installed from the PC')
        self.ui.put(('apps', apps))

    def _job_list(self, _):
        self.ui.put(('apps', self._need_phone().apps()))

    def _job_repair(self, _):
        p = self._need_phone()
        self.ui.put(('step', 'Registering apps…'))
        apps, out = p.repair()
        self.log(out.strip().splitlines()[-1] if out.strip() else 'repair done')
        self.ui.put(('apps', apps))

    def _job_remove(self, bid):
        p = self._need_phone()
        self.ui.put(('step', f'Removing {bid}…'))
        p.remove(bid)
        self.log(f'removed {bid}')
        self.ui.put(('apps', p.apps()))

    def _job_install(self, ipa):
        p = self._need_phone()
        name = os.path.basename(ipa)
        self.ui.put(('step', f'Installing {name}…'))

        def progress(sent, size):
            self.ui.put(('progress', 100.0 * sent / max(size, 1)))

        def step(msg):
            self.log(msg)
            self.ui.put(('step', msg[:90]))

        a = phoneapps.install_ipa(p, ipa, log=step, progress=progress)
        self.ui.put(('apps', p.apps()))
        self.log(f'{a["name"]} is on the home screen')


def main():
    try:
        ctypes.windll.shcore.SetProcessDpiAwareness(1)
    except Exception:
        pass
    root = tk.Tk()
    App(root)
    root.mainloop()


if __name__ == '__main__':
    main()
