"""Build a portable vision-only source bundle on Mac or Linux."""
import argparse
import configparser
import io
import tarfile
from pathlib import Path

edge = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("output", type=Path)
parser.add_argument("--ini", type=Path)
parser.add_argument("--model", type=Path, help="confirmed deployment model to carry to K8C")
parser.add_argument("--mode", choices=("debug", "full", "update"), default="debug")
parser.add_argument("--revision", default="local")
args = parser.parse_args()

if args.mode == "update" and (args.ini or args.model):
    parser.error("update uses the installed vision configuration and assets; use full to replace them")

files = [
    "main.py", "edge_client.py", "edge_backend.py", "station.py", "vision_preview.py",
    "assets/qinglv.png", "Main.qml", "MaterialIcon.qml", "requirements.txt", "mvs_probe.cpp",
    "vision/preview.cpp", "vision/vision.pro", "vision/src", "vision/tests",
    "deploy/k8c",
]
generated = {}
if args.mode != "update":
    ini = args.ini or edge / "vision/config.ini"
    cfg = configparser.ConfigParser(interpolation=None)
    cfg.optionxform = str
    with ini.open(encoding="utf-8-sig") as stream:
        cfg.read_file(stream)
    for section in cfg.sections():
        if section not in ("camera", "model", "yolo", "pipeline"):
            cfg.remove_section(section)
    model = args.model or ini.parent / cfg["model"]["path"]
    if not model.is_file() or not model.stat().st_size:
        parser.error(f"Missing RKNN model: {model}; supply --model PATH")
    weights = {path.name: path for path in (edge / "vision/models").glob("*.rknn")}
    if model.name in weights and model.read_bytes() != weights[model.name].read_bytes():
        parser.error("Custom weights with different content must use a distinct filename")
    weights[model.name] = model
    cfg["model"]["path"] = "models/" + model.name
    buf = io.StringIO()
    cfg.write(buf, space_around_delimiters=False)
    generated["vision/config.ini"] = buf.getvalue()
    files.extend(("third_party/mvs-sdk/include", "third_party/mvs-sdk/lib/aarch64",
                  "vision/models/robotic-labels.ini"))
else:
    weights = {}

if args.mode != "debug":
    generated["release-mode"] = args.mode + "\n"
    generated["revision"] = args.revision + "\n"


def bundle_filter(entry):
    if any(part.startswith(".") or part == "__pycache__" for part in Path(entry.name).parts):
        return None
    return entry


with tarfile.open(args.output, "x:gz") as tar:
    for name in files:
        tar.add(edge / name, arcname=f"ai-sorting-edge/{name}", filter=bundle_filter)
    for name, weight in sorted(weights.items()):
        tar.add(weight, arcname=f"ai-sorting-edge/vision/models/{name}")
    for name, value in generated.items():
        data = value.encode()
        entry = tarfile.TarInfo(f"ai-sorting-edge/{name}")
        entry.size = len(data)
        tar.addfile(entry, io.BytesIO(data))
print(args.output.resolve())
