#!/usr/bin/env python3
"""meccoid - terminal voice console for custom Meccanoid firmware."""
import argparse, json, os, queue, re, shutil, subprocess, sys, tempfile, threading, time

try:
    import serial
except ImportError:
    serial = None

HERE = os.path.dirname(os.path.abspath(__file__))
SAMPLE_HZ = 8064

# ----------------------------------------------------------------- TTS
def ffmpeg_to_u8(path):
    return subprocess.run(
        ["ffmpeg", "-v", "quiet", "-i", path, "-f", "u8", "-ac", "1",
         "-ar", str(SAMPLE_HZ), "-"], capture_output=True).stdout

def synth(text, voice):
    engine = voice.get("engine", "espeak")
    with tempfile.TemporaryDirectory() as td:
        out = os.path.join(td, "a.wav")
        if engine == "espeak":
            subprocess.run(["espeak-ng", "-v", voice.get("variant", "en"),
                            "-p", str(voice.get("pitch", 45)),
                            "-s", str(voice.get("speed", 150)),
                            "-a", str(voice.get("amp", 180)),
                            "-w", out, text], check=True)
        elif engine == "piper":
            subprocess.run(["piper", "-m", voice["model"], "-f", out],
                           input=text.encode(), check=True)
        elif engine == "say":
            subprocess.run(["say", "-v", voice.get("variant", "Alex"),
                            "-o", out, text], check=True)
        else:
            raise SystemExit(f"unknown engine {engine}")
        return ffmpeg_to_u8(out)

# ----------------------------------------------------------------- link
class Link:
    def __init__(self, port, baud, mock=False):
        self.mock, self.lines, self.acks = mock, queue.Queue(), queue.Queue()
        self.ser = None if mock else serial.Serial(port, baud, timeout=0.05)
        if not mock:
            threading.Thread(target=self._reader, daemon=True).start()

    def _reader(self):
        buf = b""
        while True:
            chunk = self.ser.read(256)
            for ch in chunk:
                if ch == 0x52:            # 'R' = send more audio
                    self.acks.put(1)
                elif ch in (10, 13):
                    if buf:
                        self.lines.put(buf.decode("ascii", "replace")); buf = b""
                else:
                    buf += bytes([ch])

    def send(self, cmd, wait=True, timeout=30):
        if self.mock:
            if cmd.startswith("AUDIO"):
                n = int(cmd.split()[1])
                for _ in range(0, n, 256):
                    self.acks.put(1); time.sleep(0.001)
                self.lines.put("OK")
            else:
                self.lines.put("ERR mock" if cmd.startswith("X") else "OK")
        else:
            self.ser.write((cmd + "\n").encode())
            self.ser.flush()
        if not wait:
            return ""
        try:
            return self.lines.get(timeout=timeout)
        except queue.Empty:
            return "ERR timeout"

    def play(self, pcm):
        self.send(f"AUDIO {len(pcm)}", wait=False)
        for i in range(0, len(pcm), 256):
            self.acks.get(timeout=10)
            if not self.mock:
                self.ser.write(pcm[i:i + 256]); self.ser.flush()

# ----------------------------------------------------------------- app
class App:
    def __init__(self, link, cfg, out_mode):
        self.link, self.cfg, self.out = link, cfg, out_mode
        self.voices, self.macros = cfg["voices"], cfg["macros"]
        self.voice = cfg.get("default_voice", "robot")

    def say(self, text):
        v = self.voices.get(self.voice, self.voices["robot"])
        pcm = synth(text, v)
        if self.out == "robot":
            self.link.send(f"VOICE {v.get('device', 'normal')}")
            self.link.play(pcm)
            self.link.send("VOICE normal")
        else:
            path = os.path.join(tempfile.gettempdir(), "say.wav")
            subprocess.run(["ffmpeg", "-v", "quiet", "-y", "-f", "u8", "-ar",
                            str(SAMPLE_HZ), "-ac", "1", "-i", "-", path],
                           input=pcm)
            subprocess.run(["aplay", "-q", path] if shutil.which("aplay")
                           else ["afplay", path])

    def run_macro(self, name):
        for step in self.macros.get(name, []):
            if step.startswith("say:"):
                self.say(step[4:])
            else:
                r = self.link.send(step)
                if r.startswith("ERR"):
                    print(f"  ! {step} -> {r}")

    def repl(self):
        try:
            import readline
            words = list(self.macros) + ["say", "voice", "macros", "help", "quit"]
            readline.set_completer(lambda t, s: [w for w in words if w.startswith(t)][s]
                                   if s < len([w for w in words if w.startswith(t)]) else None)
            readline.parse_and_bind("tab: complete")
        except ImportError:
            pass
        print("meccoid ready. 'help' for commands, 'quit' to exit.")
        while True:
            try:
                raw = input("meccoid> ").strip()
            except (EOFError, KeyboardInterrupt):
                print(); break
            if not raw:
                continue
            cmd, _, rest = raw.partition(" ")
            if cmd in ("quit", "exit"):
                break
            elif cmd == "help":
                print(self.link.send("HELP"))
                print("host: say <text> | voice <name> | voice list | macros | !<shell>")
            elif cmd == "say":
                self.say(rest)
            elif cmd == "voice":
                if rest in ("list", ""):
                    print("voices:", ", ".join(self.voices))
                elif rest in self.voices:
                    self.voice = rest; print("voice ->", rest)
                else:
                    print("no such voice")
            elif cmd == "macros":
                print("macros:", ", ".join(self.macros))
            elif cmd in self.macros:
                self.run_macro(cmd)
            elif cmd.startswith("!"):
                subprocess.run(raw[1:], shell=True)
            else:
                print(self.link.send(raw))

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="/dev/ttyACM0")
    ap.add_argument("--baud", type=int, default=250000)
    ap.add_argument("--out", choices=["robot", "local"], default="robot")
    ap.add_argument("--mock", action="store_true")
    ap.add_argument("--voice")
    ap.add_argument("--say")
    ap.add_argument("--macro")
    a = ap.parse_args()

    cfg = json.load(open(os.path.join(HERE, "voices.json")))
    cfg["macros"] = json.load(open(os.path.join(HERE, "macros.json")))
    app = App(Link(a.port, a.baud, a.mock), cfg, a.out)
    if a.voice: app.voice = a.voice
    if a.say: app.say(a.say)
    elif a.macro: app.run_macro(a.macro)
    else: app.repl()

if __name__ == "__main__":
    main()