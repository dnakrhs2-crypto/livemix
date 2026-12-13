"""Check system load before each trial. Run from the respective worktree."""
import datetime
import json
import os
from pathlib import Path
import subprocess
import sys
import time

import psutil

sys.stdout.reconfigure(encoding="utf-8")
ROOT = Path(__file__).resolve().parents[2]
os.chdir(ROOT)


def quiet(dest, gpu=True):
    dest.mkdir(parents=True, exist_ok=True)
    until = time.monotonic() + 900
    consecutive = 0
    while True:
        cpu = psutil.cpu_percent(1.5)
        utilization = []
        if gpu:
            line = subprocess.check_output(["nvidia-smi", "--query-gpu=utilization.gpu,utilization.encoder,utilization.decoder",
                                            "--format=csv,noheader,nounits"], text=True, creationflags=subprocess.CREATE_NO_WINDOW)
            utilization = list(map(int, line.splitlines()[0].split(",")))
        ok = cpu < 15 and (not gpu or (max(utilization) < 8 and utilization[1] == 0))
        consecutive = consecutive + 1 if ok else 0
        info = dict(time=datetime.datetime.now().isoformat(timespec="seconds"), cpu=cpu, gpuEncDec=utilization,
                    affinity=psutil.Process().cpu_affinity(), priority=int(psutil.Process().nice()))
        with (dest / "load.jsonl").open("a", encoding="utf-8") as log:
            print(json.dumps(info), file=log)
        if consecutive >= 3:
            print(dest, info, flush=True)
            return
        if time.monotonic() > until:
            raise TimeoutError("Busy. No measurement started.")


def isolated(tmp):
    env = dict(os.environ, PYTHONIOENCODING="utf-8")
    for name in ["TEMP", "TMP", "APPDATA", "LOCALAPPDATA"]:
        sub = tmp / name
        sub.mkdir(exist_ok=True)
        env[name] = str(sub)
    return env


def ffmpeg(*args):
    subprocess.run(["ffmpeg", "-nostdin", "-v", "error", *map(str, args)], check=True,
                   creationflags=subprocess.CREATE_NO_WINDOW)


def create(tmp, mode):
    if mode in {"headers", "headersparse"}:
        import struct
        count = 48000 * 30 * 3
        header = struct.pack("<4sI4s4sIHHIIHH4sI", b"RIFF", count+36, b"WAVE", b"fmt ", 16, 1,
                             1, 48000, 144000, 3, 24, b"data", count)
        payload = bytes(count)
        for mic in range(1, 9):
            directory = tmp / "media/takes/12345678-0000-0000-0000-000000000000/audio" / f"mic{mic:02d}"
            directory.mkdir(parents=True)
            for n in range(1, 121):
                with (directory / f"{n:06d}.wav").open("wb") as f:
                    f.write(header)
                    if mode == "headers":
                        f.write(payload)
                    else:
                        f.truncate(count+44)
    if mode in {"audio", "switch"}:
        import math
        import wave
        tone = b"".join(int(450000*math.sin(i*math.pi/60)).to_bytes(3, "little", signed=True) for i in range(48000))
        directory = tmp / "media" if mode == "switch" else tmp
        directory.mkdir(exist_ok=True)
        for j in range(8):
            with wave.open(str(directory / f"{j}.wav"), "wb") as f:
                f.setnchannels(1)
                f.setsampwidth(3)
                f.setframerate(48000)
                f.writeframes(tone * (24 if mode == "switch" else 12))
    if mode in {"seek", "index"}:
        import shutil
        # Generate independent MP4s at different paths. A copied bitstream keeps the GOPs paired.
        ffmpeg("-f", "lavfi", "-i", "testsrc2=size=1920x1080:rate=60", "-t", 6, "-threads", 6, "-c:v", "libx264",
               "-preset", "veryfast", "-g", 60, "-sc_threshold", 0, "-bf", 0, "-b:v", "35M", "-maxrate", "35M",
               "-colorspace", "bt709", "-color_trc", "bt709", "-color_primaries", "bt709", "-color_range", "tv",
               "-bufsize", "70M", "-minrate", "35M", "-x264-params", "nal-hrd=cbr", tmp / "seed.mp4")
        ffmpeg("-stream_loop", 99 if mode == "index" else 9, "-i", tmp / "seed.mp4", "-c", "copy", tmp / "0.mp4")
        shutil.copyfile(tmp / "0.mp4", tmp / "1.mp4")


if __name__ == "__main__":
    import tempfile
    hidden = "C:/Users/claude/tools/claude_harness/run_tests_hidden_desktop.py"
    build = ROOT / "build/vs2022/recorder"
    for trial in sys.argv[1:] or ["timeline", "audio", "index", "seek", "dual", "switch", "colour", "headers"]:
        mode = trial.split("+")[0]
        dest = ROOT / "build/perf1213" / trial
        dest.mkdir(parents=True, exist_ok=True)
        log = dest / "measure.log"
        with tempfile.TemporaryDirectory(dir=dest) as dirname:
            tmp = Path(dirname)
            create(tmp, mode)
            cmd = [build / "Release/TallyPerf.exe", log, "headers" if mode == "headersparse" else mode, tmp]
            if mode in {"dual", "dual10"}:
                cmd = [build / "RecorderProbe_artefacts/Release/RecorderProbe.exe", log, "dual-load", "--synthetic",
                       "--synthetic-audio", "--seconds", "600" if mode == "dual10" else "60",
                       "--project-fps", "60", "--project-dir", tmp / "take",
                       "--report", dest / "dual.json"]
            quiet(dest, mode in {"dual", "dual10", "seek", "colour"})
            limits = ["--idle", "0"] if mode == "dual10" else []
            result = subprocess.call([sys.executable, "-B", hidden, *limits, *cmd], env=isolated(tmp))
            print(log.read_text(encoding="utf-8-sig", errors="replace")[-500:], flush=True)
            if result:
                raise SystemExit(result)
            if mode == "dual10":
                # The product probe has already verified every frame and PTS.
                # Reopen those same finalized MP4s via the playback indexer.
                for i in range(2):
                    source, = (tmp / "take").rglob(f"cam{i+1}.mp4")
                    os.link(source, tmp / f"{i}.mp4")
                index = dest.with_name("takeindex"+trial[len(mode):])
                quiet(index, False)
                subprocess.run([sys.executable, "-B", hidden, build / "Release/TallyPerf.exe",
                                index / "measure.log", "index", tmp], env=isolated(tmp), check=True)
