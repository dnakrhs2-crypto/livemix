import csv
import json
import math
from pathlib import Path
import statistics
import sys

sys.stdout.reconfigure(encoding="utf-8")
ROOT = Path(__file__).resolve().parents[2]


def summary(samples):
    data = sorted(samples)
    if not data:
        return {}
    return dict(n=len(data), p50=round(statistics.median(data), 4),
                p95=round(data[math.ceil(.95*len(data))-1], 4), max=round(max(data), 4),
                over16=sum(x > 1000/60 for x in data), over33=sum(x > 1000/30 for x in data),
                over50=sum(x > 50 for x in data))


def read(path):
    return json.loads(path.read_text(encoding="utf-8-sig"))


def before(folder):
    return json.loads((folder / "load.jsonl").read_text(encoding="utf-8").splitlines()[-1])


def output(data):
    text = json.dumps(data, ensure_ascii=False, indent=2)
    if len(sys.argv) > 1:
        Path(sys.argv[1]).write_text(text+"\n", encoding="utf-8")
    else:
        print(text)


def report(folder):
    info = {"before": before(folder)}
    rows, ticks, seeks = {}, {}, {}
    colour, switches, silences = [], {}, {}
    log = (folder / "measure.log").read_text(encoding="utf-8-sig")
    if "RUN_EXIT=0 " not in log:
        raise ValueError(f"{folder} needs a successful trial")
    if folder.name.split("+")[0] in {"dual", "dual10", "dual128", "dual256"}:
        raw = read(folder / "dual.json")
        take = raw["takes"][0]
        info["result"] = raw["result"]
        info["bufferFrames"] = raw["bufferFrames"]
        for line in log.splitlines():
            if line.startswith("pcm-ok,"):
                info["pcmVerified"] = list(map(int, line.split(",")[1:]))
        info["timing"] = {k: v for k, v in take.items() if k.endswith("Ms") or k in {"timingDefinition", "headerCount"}}
        if "recordedIndexMs" in take:
            info["recordedIndex"] = summary(take["recordedIndexMs"])
        info["audio"] = {k: take["audio"][k] for k in ("convertedSamples", "xruns", "rawOverflow", "rawInvalid", "errorCode", "timingQueueDrops")}
        info["capture"] = [{"overflow": c["video"]["surfaceOverflow"], "failed": c["video"]["failed"],
                            "maxSubmitMs": c["video"]["encoder"]["maxSubmitReceiveMs"],
                            "highWater": c["video"]["surfaceHighWater"]} for c in take["cameras"]]
        info["video"] = [{k: lane[k] for k in ("camera", "decodedFrames", "result", "pixelOrPtsErrors")}
                         for lane in raw["pixelOracles"]]
        for lane in raw["sources"]:
            tele = lane["telemetry"]
            info[str(lane["slot"])] = dict(counts=tele["counts"], worker=tele["timings"]["workerTotal"],
                                           colour=tele["timings"]["colourNormalise"])
        return info
    for row in csv.reader(log.splitlines()):
        if not row:
            continue
        if row[0] == "row":
            rows.setdefault(f"{row[1]}-{row[2]}", []).append(list(map(float, row[3:])))
        if row[0] == "tick":
            ticks.setdefault(row[1], []).append(list(map(float, row[2:])))
        if row[0] == "seek-info":
            seeks.setdefault(row[1], []).append(list(map(float, row[2:])))
        if row[0] == "rapid-seek":
            info["rapidSeek"] = list(map(int, row[1:]))
        if row[0] == "colour":
            colour.append(list(map(float, row[1:])))
        if row[0] == "mute":
            switches.setdefault(row[1], []).append(list(map(float, row[2:])))
        if row[0] == "silence":
            silences.setdefault(row[1], []).append(list(map(float, row[2:])))
        if row[0] == "short-bank":
            info.setdefault("short-bank-"+row[1], []).append(int(row[2]))
        if row[0] in {"change", "callback"}:
            info[row[0]+"-"+row[1]] = list(map(float, row[2:]))
        if row[0] in {"audio-info", "paint-info", "index-info", "mix-delay", "device"}:
            info.setdefault(row[0], []).append(list(map(float, row[1:])))
    phases = "validate delta equality plan links tidy wave scan wav derived gpuMap headerOpen headerCheck".split()
    for key, data in rows.items():
        # Plan preparation includes its own validation. Do not sum those columns.
        names = phases[:len(data[0])//2]
        info[key] = {name: summary(col) for name, col in zip(["wall", *names], zip(*data)) if max(col)}
        info[key]["calls"] = {k: statistics.median(col) for k, col in zip(names, list(zip(*data))[len(names)+1:]) if max(col)}
        if key.startswith("headers-"):
            info[key]["first"] = dict(zip(["wall", *names], data[0]))
            info[key]["warm"] = summary(row[0] for row in data[1:])
    if colour:
        info["colour"], info["map"] = [summary(col) for col in zip(*colour)]
    for key, data in switches.items():
        losses = silences.get(key, [])
        info["switch-"+key] = dict(update=summary(r[2] for r in data), silences=len(losses),
                                    lostMs=summary(r[1] for r in losses),
                                    gapsMs=summary(next((ms for pos, ms in losses if 0 <= pos-at < 500), 0)
                                                   for at, _, _ in data))
    for key, data in seeks.items():
        info[f"seek-{key}"] = {name: summary(col) for name, col in zip(
            ["ready", "decoder", "decode", "convert", "frames", "hit", "prefix", "converted", "gpuWait", "videoMHz"], zip(*data))}
        if key == "0":
            info["coldSeek"] = data[0]
            info["warmSeek"] = summary(r[0] for r in data[1:])
    for key, data in ticks.items():
        info[f"service-{key}"] = dict(gaps=summary(r[1] for r in data[1:]),
                                      targets=len({r[2] for r in data if r[2]<360}),
                                      paints=summary(r[3] for r in data if (r[4] if len(r)>4 else r[3]>.5)))
    return info


base = ROOT / "build/perf1213"
output({folder.name: report(folder) for folder in sorted(base.iterdir())
        if (folder / "measure.log").exists() and (folder / "load.jsonl").exists()})
