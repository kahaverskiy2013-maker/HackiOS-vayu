#!/usr/bin/env python3
"""Пульт для телефона: экран, мышь вместо тача, старт/стоп прогона и лог.

    ./tools/vayu-mouse.py

Сверху — экран телефона (клик = тап, зажал и повёл = свайп). Под ним — настройки и кнопки,
внизу — лог: что делается и чем кончилось (OKAY/FAILED, сколько залилось, сколько живёт прогон).

Кнопка "Старт":
  1. смотрит, где телефон (Android / стоковый fastboot / загрузчик), при нужде поднимает загрузчик;
  2. заливает в память системный образ (userland/system.apfs, 2.5 ГБ) — если включена галка;
  3. запускает прогон ядра на заданное число секунд.
Кнопка "Стоп" заканчивает прогон. Пока прогон жив, тач с мыши уходит в телефон.

Почему тач работает: пока ядро крутится, загрузчик отвечает на fastboot, а ядро читает кольцо
тач-сэмплов из его памяти (bsd/dev/vayu_remote_touch.c). Отсюда "fastboot oem touch ...".
"""
import argparse
import os
import re
import signal
import subprocess
import sys
import threading
import time
import tkinter as tk
from tkinter import ttk

ROOT = os.path.dirname(os.path.dirname(os.path.realpath(__file__)))
LOCK = os.path.join(os.environ.get("XDG_RUNTIME_DIR", "/tmp"), "hackios-phone.lock")
RUNLOCK = os.path.join(os.environ.get("XDG_RUNTIME_DIR", "/tmp"), "hackios-phone.run")
SHOT = os.path.join(os.environ.get("XDG_RUNTIME_DIR", "/tmp"), "vayu-mouse.png")
LOGFILE = os.path.join(ROOT, "logs", "vayu-mouse.log")
PANEL = (1080, 2400)
SUB = 3
VIEW = (PANEL[0] // SUB, PANEL[1] // SUB)
DRAG_HZ = 25
SYSTEM_IMAGE = "userland/system.apfs"
ENV = dict(os.environ)
ENV["PATH"] = os.path.expanduser("~/.local/vayu-tools/usr/bin") + ":" + ENV.get("PATH", "")
ENV["LD_LIBRARY_PATH"] = os.path.expanduser("~/.local/vayu-tools/usr/lib/x86_64-linux-gnu") + ":" + os.path.expanduser("~/.local/vayu-tools/usr/lib/x86_64-linux-gnu/android") + ":" + ENV.get("LD_LIBRARY_PATH", "")


def sh(cmd, timeout=60):
    """Запустить команду и по таймауту убить всю её группу процессов.

    subprocess.run(timeout=...) убивает только прямого ребёнка, а у нас цепочка
    flock -> timeout -> fastboot: убитая оболочка оставляет fastboot держать USB-устройство
    (в непрерываемом ожидании, откуда его уже ничем не выковырять), и все следующие
    команды получают "< waiting for any device >". Группа процессов гасится целиком.
    """
    try:
        p = subprocess.Popen(cmd, cwd=ROOT, env=ENV, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, text=True, start_new_session=True)
    except OSError as e:
        return "!!! " + str(e)
    try:
        out, _ = p.communicate(timeout=timeout)
        return (out or "").strip()
    except subprocess.TimeoutExpired:
        try:
            os.killpg(p.pid, signal.SIGKILL)
        except OSError:
            pass
        try:
            out, _ = p.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            out = ""
        return ("!!! таймаут: " + " ".join(cmd) + "\n" + (out or "")).strip()


def fb(*args, timeout=15):
    return sh(["flock", "-w", "20", LOCK, "timeout", str(timeout), "fastboot", *args], timeout + 10)


def device_state():
    devs = sh(["fastboot", "devices"], timeout=10)
    if "xnuloader" in devs:
        return "loader"
    if re.search(r"\w+\s+fastboot", devs):
        return "fastboot"
    if sh(["adb", "get-state"], timeout=10) == "device":
        return "android"
    return "absent"


def run_is_live():
    p = subprocess.run(["flock", "-n", RUNLOCK, "true"], capture_output=True)
    return p.returncode != 0


def to_wire(x, y):
    """Пиксели панели -> то, что ждёт ядро: доли экрана в 0..65535.

    redwood_touch_post() кладёт в /dev/redwood-touch не пиксели, а 16.16-доли:
    inject.c делит x и y на 65535, прежде чем отдать событие в IOHID. Если послать
    1080x2400 как есть, палец улетает в левый верхний угол экрана.
    """
    wx = max(0, min(65535, int(x) * 65535 // PANEL[0]))
    wy = max(0, min(65535, int(y) * 65535 // PANEL[1]))
    return wx, wy


def touch(kind, x, y, finger=0):
    wx, wy = to_wire(x, y)
    return "OKAY" in fb("oem", "touch", kind, str(finger), str(wx), str(wy))


def button(name):
    return "OKAY" in fb("oem", "touch", "button", name)


class Sender:
    """Тачи уходят по одному и по порядку, окно не блокируют."""

    def __init__(self, app):
        self.app = app
        self.queue = []
        self.lock = threading.Lock()
        self.sent = 0
        threading.Thread(target=self._run, daemon=True).start()

    def put(self, kind, x, y):
        with self.lock:
            self.queue.append((kind, x, y))

    def _run(self):
        while True:
            with self.lock:
                item = self.queue.pop(0) if self.queue else None
            if item is None:
                time.sleep(0.004)
                continue
            if not touch(*item):
                self.app.log("тач: FAILED (прогон не идёт?)", quiet=True)
            else:
                self.sent += 1


class App:
    def __init__(self, seconds, auto_run, shot_every):
        self.root = tk.Tk()
        self.seconds = tk.StringVar(value=str(seconds))
        self.shot_every = tk.StringVar(value=str(shot_every))
        self.upload = tk.BooleanVar(value=False)
        self.status = tk.StringVar(value="смотрю на телефон...")
        self.shot_interval = max(0.0, float(shot_every))
        self.shot_every.trace_add("write", self._shot_changed)
        self.pressed = False
        self.last_move = 0.0
        self._shot_gate = threading.Lock()
        self.photo = None
        self.dirty = True
        self.busy = False
        self.busy_since = time.time()
        self.runner = None
        self.auto_run = auto_run

        self.root.title("vayu: пульт")
        self.root.configure(bg="#101010")
        self.root.geometry("+40+40")

        # ---- экран ----
        self.canvas = tk.Canvas(self.root, width=VIEW[0], height=VIEW[1], highlightthickness=0,
                                bg="#101010", cursor="crosshair")
        self.canvas.pack()
        self.canvas.bind("<ButtonPress-1>", self.down)
        self.canvas.bind("<B1-Motion>", self.move)
        self.canvas.bind("<ButtonRelease-1>", self.up)
        self.root.bind("r", lambda e: self.refresh())
        self.root.bind("q", lambda e: self.quit())
        self.draw_placeholder()

        # ---- кнопки ----
        bar = tk.Frame(self.root, bg="#101010")
        bar.pack(fill="x")
        self.start_btn = self._button(bar, "Старт", self.start, "#1d3a1d")
        self.stop_btn = self._button(bar, "Стоп", self.stop, "#3a1d1d")
        self._button(bar, "Home", lambda: button("home"))
        self._button(bar, "Lock", lambda: button("lock"))
        self._button(bar, "Vol-", lambda: button("voldown"))
        self._button(bar, "Vol+", lambda: button("volup"))
        self._button(bar, "Обновить", self.refresh)

        # ---- настройки ----
        box = tk.Frame(self.root, bg="#101010")
        box.pack(fill="x", pady=2)
        tk.Label(box, text="прогон, с:", bg="#101010", fg="#8899aa").pack(side="left", padx=(4, 2))
        tk.Entry(box, textvariable=self.seconds, width=6, bg="#1c1c1c", fg="#dddddd",
                 insertbackground="#dddddd", relief="flat").pack(side="left")
        tk.Checkbutton(box, text="заливать образ (2 мин)", variable=self.upload, bg="#101010",
                       fg="#8899aa", selectcolor="#1c1c1c", activebackground="#101010",
                       activeforeground="#dddddd").pack(side="left", padx=8)
        tk.Label(box, text="скрин каждые, с:", bg="#101010", fg="#8899aa").pack(side="left")
        tk.Entry(box, textvariable=self.shot_every, width=4, bg="#1c1c1c", fg="#dddddd",
                 insertbackground="#dddddd", relief="flat").pack(side="left", padx=(2, 6))
        tk.Label(box, text="(0 — не обновлять)", bg="#101010", fg="#5a6675").pack(side="left")

        # ---- лог ----
        logbox = tk.Frame(self.root, bg="#101010")
        logbox.pack(fill="both", expand=True)
        self.logw = tk.Text(logbox, height=9, bg="#0a0c10", fg="#b9c6d6", relief="flat",
                            insertbackground="#b9c6d6", wrap="word")
        scroll = ttk.Scrollbar(logbox, command=self.logw.yview)
        self.logw.configure(yscrollcommand=scroll.set, state="disabled")
        self.logw.pack(side="left", fill="both", expand=True)
        scroll.pack(side="right", fill="y")

        tk.Label(self.root, textvariable=self.status, bg="#0a0c10", fg="#7f8ea3",
                 anchor="w", padx=6, pady=3).pack(fill="x")

        threading.Thread(target=self._watcher, daemon=True).start()
        threading.Thread(target=self._shots, daemon=True).start()
        self.root.after(400, self._draw)
        self.sender = Sender(self)
        self.log("готов. Телефон: %s" % device_state())
        if auto_run:
            self.root.after(500, self.start)

    # ---- мелочи -----------------------------------------------------------
    def _button(self, parent, text, cmd, bg="#1c1c1c"):
        b = tk.Button(parent, text=text, command=cmd, bg=bg, fg="#dddddd",
                      activebackground="#333333", relief="flat", padx=7, pady=2)
        b.pack(side="left", padx=2, pady=3)
        return b

    def log(self, text, quiet=False):
        stamp = time.strftime("%H:%M:%S")

        def put():
            try:
                with open(LOGFILE, "a") as f:
                    f.write("%s  %s\n" % (stamp, text))
            except OSError:
                pass
            self.logw.configure(state="normal")
            self.logw.insert("end", "%s  %s\n" % (stamp, text))
            self.logw.see("end")
            self.logw.configure(state="disabled")
        self.root.after(0, put)
        if not quiet:
            self.root.after(0, lambda: self.status.set(text))

    def busy_set(self, on):
        if on:
            self.busy_since = time.time()

        def put():
            self.busy = on
            self.start_btn.configure(state="disabled" if on else "normal")
            self.stop_btn.configure(state="normal" if on else "disabled")
        self.root.after(0, put)

    def _shot_changed(self, *_):
        try:
            self.shot_interval = max(0.0, float(self.shot_every.get()))
        except ValueError:
            self.shot_interval = 0.0

    def draw_placeholder(self):
        self.canvas.delete("all")
        self.canvas.create_text(VIEW[0] // 2, VIEW[1] // 2, fill="#555555",
                                text="ждём экран...", font=("TkDefaultFont", 12))

    def refresh(self):
        self.dirty = True

    # ---- картинка ---------------------------------------------------------
    def _shots(self):
        while True:
            wait = self.shot_interval if self.shot_interval > 0 else 1.0
            # Один снимок за раз: если предыдущий ещё висит (занят замок, fastboot тормозит),
            # второй только встанет в очередь и добавит ещё один fastboot в ту же пробку.
            if self.shot_interval > 0 and not self.pressed and self._shot_gate.acquire(blocking=False):
                try:
                    out = sh([os.path.join(ROOT, "xl"), "screenshot", SHOT], timeout=45)
                    if not os.path.exists(SHOT):
                        self.log("скрин: " + (out.splitlines()[-1] if out else "нет ответа"), quiet=True)
                    self.dirty = True
                finally:
                    self._shot_gate.release()
            time.sleep(wait)

    def _draw(self):
        if self.dirty:
            self.dirty = False
            try:
                im = tk.PhotoImage(file=SHOT)
                self.photo = im.subsample(SUB, SUB) if im.width() > VIEW[0] else im
                self.canvas.delete("all")
                self.canvas.create_image(0, 0, anchor="nw", image=self.photo)
            except Exception:
                pass
        self.root.after(400, self._draw)

    # ---- состояние --------------------------------------------------------
    def _watcher(self):
        beat = time.time()
        while True:
            if self.busy and time.time() - beat > 15:
                beat = time.time()
                self.log("... ещё работаю (%d с)" % int(time.time() - self.busy_since), quiet=True)
            if not self.busy:
                beat = time.time()
            live = run_is_live()
            if live and self.runner is not None and self.runner.poll() is not None:
                code = self.runner.returncode
                self.log("прогон закончился (код %s)" % code)
                self.runner = None
            if not live and self.runner is not None and self.runner.poll() is not None:
                self.runner = None
            if not self.busy and not live:
                st = device_state()
                self.root.after(0, lambda s=st: self.status.set(
                    {"loader": "загрузчик на связи, жми Старт",
                     "fastboot": "стоковый fastboot, жми Старт",
                     "android": "Android, жми Старт",
                     "absent": "телефона нет на USB"}[s]))
            time.sleep(3)

    # ---- старт/стоп -------------------------------------------------------
    def start(self):
        if self.busy:
            return
        try:
            secs = int(self.seconds.get())
        except ValueError:
            self.log("!!! прогон, с: нужно число")
            return
        self.busy_set(True)
        threading.Thread(target=self._start_worker, args=(secs, self.upload.get()), daemon=True).start()

    def _start_worker(self, secs, upload):
        try:
            if run_is_live():
                self.log("прогон уже идёт — сначала Стоп")
                return
            state = device_state()
            self.log("состояние: %s" % state)
            if state == "absent":
                self.log("!!! телефон не виден по USB")
                return
            if state in ("fastboot", "android"):
                self.log("поднимаю загрузчик (xl enter)...")
                out = sh([os.path.join(ROOT, "xl"), "enter"], timeout=400)
                if "OKAY" not in out and "xl:" in out:
                    self.log("!!! загрузчик не поднялся: " + out.splitlines()[-1])
                    return
                self.log("загрузчик поднят")
            if upload:
                size = os.path.getsize(os.path.join(ROOT, SYSTEM_IMAGE)) / (1 << 20)
                self.log("заливаю образ %.0f МБ (это ~2 мин)..." % size)
                t0 = time.time()
                out = sh([os.path.join(ROOT, "xl"), "ramdisk", SYSTEM_IMAGE], timeout=1800)
                line = out.splitlines()[-1] if out else "нет ответа"
                if "uploaded" in line:
                    self.log("образ OK: %s (%.0f с)" % (line.replace("xl: ", ""), time.time() - t0))
                else:
                    self.log("!!! образ не залился: " + line)
                    return
            self.log("запускаю прогон на %d с..." % secs)
            env = dict(ENV)
            env["XL_SECS"] = str(secs)
            # cpus=8: лоадер сам вшивает cpus=1 только если в cmdline нет своего cpus=; на одном
            # ядре программный рендерер CoreAnimation даёт ~9 fps, на восьми ожидаем в разы больше.
            # bootcpu=7: без него загрузчик прыгает в ядро на своём же ядре (core 0) и на всё
            # время прогона исчезает — некому опрашивать USB, поэтому тач, скриншоты и Стоп
            # молчат, а хост в конце концов считает, что телефон отвалился. С bootcpu=7 ядро
            # уходит на большое ядро, UEFI остаётся на core 0 и продолжает отвечать.
            # bootui_off=1: оверлей загрузчика (прогресс + хвост лога) честно перерисовывает
            # кусок бутовой картинки поверх SpringBoard раз в секунду и не выключается by
            # design — для прогона с хоста он только мешает, не рисуем вовсе.
            env["XL_CMDLINE"] = ("-v loader_return_after=%d sb_delay=8 "
                                 "touchscreen=1 ts_norst=1 ts_poll=1 "
                                 "bootcpu=7 cpus=8 buttons=1" % secs)
            self.runner = subprocess.Popen([os.path.join(ROOT, "xl"), "run"], cwd=ROOT, env=env,
                                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                           text=True, bufsize=1)
            self.log("прогон идёт")
            proc = self.runner
            self.busy_set(False)
            threading.Thread(target=self._read_run, args=(proc,), daemon=True).start()
        finally:
            self.busy_set(False)

    def _read_run(self, proc):
        for line in proc.stdout:
            line = line.strip()
            if line:
                self.log("xl: " + line)
        proc.wait()
        self.log("прогон закончился (код %s)" % proc.returncode)
        if self.runner is proc:
            self.runner = None

    def stop(self):
        if self.busy:
            return
        self.busy_set(True)

        def work():
            self.log("останавливаю прогон...")
            out = sh([os.path.join(ROOT, "xl"), "stop"], timeout=180)
            self.log("стоп: " + (out.splitlines()[-1] if out else "нет ответа"))
            self.runner = None
            self.busy_set(False)
        threading.Thread(target=work, daemon=True).start()

    # ---- мышь -> тач ------------------------------------------------------
    def _where(self, event):
        x = event.x * PANEL[0] // VIEW[0]
        y = event.y * PANEL[1] // VIEW[1]
        return max(0, min(PANEL[0] - 1, x)), max(0, min(PANEL[1] - 1, y))

    def down(self, event):
        self.pressed = True
        x, y = self._where(event)
        self.sender.put("down", x, y)
        self.last_move = time.time()

    def move(self, event):
        now = time.time()
        if not self.pressed or now - self.last_move < 1.0 / DRAG_HZ:
            return
        self.last_move = now
        x, y = self._where(event)
        self.sender.put("move", x, y)

    def up(self, event):
        if not self.pressed:
            return
        self.pressed = False
        self.dirty = True
        x, y = self._where(event)
        self.sender.put("up", x, y)

    def quit(self):
        if run_is_live() and self.runner is not None:
            self.stop()
            time.sleep(1)
        self.root.destroy()

    def run(self):
        self.root.mainloop()


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--seconds", type=int, default=1800, help="длина прогона, с")
    ap.add_argument("--shot-every", type=float, default=3.0, help="обновлять экран каждые N с (0 — нет)")
    ap.add_argument("--no-run", action="store_true", help="не запускать прогон самому")
    ap.add_argument("--tap", nargs=2, type=int, metavar=("X", "Y"))
    ap.add_argument("--button", choices=["home", "lock", "volup", "voldown"])
    args = ap.parse_args()

    if args.tap:
        ok = touch("down", *args.tap) and touch("up", *args.tap)
        print("OK" if ok else "FAILED")
        return 0 if ok else 1
    if args.button:
        return 0 if button(args.button) else 1

    App(args.seconds, not args.no_run, args.shot_every).run()
    return 0


if __name__ == "__main__":
    sys.exit(main())
