"""Pack model-free ARM64 executables, Qt resources and target CPython bytecode on a build host."""
import argparse
import hashlib
import re
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
import xml.etree.ElementTree as xml

parser = argparse.ArgumentParser(description=__doc__)
for option in ("native", "rcc", "tag", "revision", "output"):
    parser.add_argument("--" + option, required=True)
parser.add_argument("--target", choices=("focal", "noble"), default="focal")
interpreter = parser.add_mutually_exclusive_group(required=True)
interpreter.add_argument("--python", dest="python")
interpreter.add_argument("--python38", dest="python", help="legacy spelling for Focal")
args = parser.parse_args()
python_minor = {"focal": 8, "noble": 12}[args.target]
if not re.fullmatch(r"v[0-9]+\.[0-9]+\.[0-9]+([.-][a-zA-Z0-9.-]+)?", args.tag):
    parser.error("invalid Release tag")
if args.target == "noble" and not re.fullmatch(r"[a-f0-9]{40}", args.revision):
    parser.error("Noble releases require the full Git commit SHA")

edge = Path(__file__).resolve().parents[3]
dest = Path(args.output).resolve()
with tempfile.TemporaryDirectory() as folder:
    root = Path(folder)
    app = root / "app"
    (app / "vision").mkdir(parents=True)
    modules = ("main", "edge_client", "edge_backend", "vision_preview", "station", "sealed_vision")
    sources = [
        str((Path(__file__).parent if name == "sealed_vision" else edge) / (name + ".py"))
        for name in modules
    ]
    compile_sources = """
import py_compile
from pathlib import Path
import sys

minor, output, *sources = sys.argv[1:]
if sys.implementation.name != "cpython" or sys.version_info[:2] != (3, int(minor)):
    sys.exit(f"Expected CPython 3.{minor}")
for filename in sources:
    source = Path(filename)
    py_compile.compile(filename, str(Path(output) / (source.stem + ".pyc")),
                       source.name, doraise=True)
"""
    subprocess.run([args.python, "-c", compile_sources, str(python_minor), str(app), *sources], check=True)
    inputs = ["Main.qml", "MaterialIcon.qml", "assets/qinglv.png"]
    doc = xml.Element("RCC")
    qres = xml.SubElement(doc, "qresource", prefix="/")
    for name in inputs:
        xml.SubElement(qres, "file", alias=name).text = str(edge / name)
    qrc = root / "resources.qrc"
    xml.ElementTree(doc).write(qrc)
    subprocess.run([args.rcc, "--binary", "--no-compress", "--format-version", "1", "-o", str(app / "edge-ui.rcc"), str(qrc)],check=True)
    (app / "assets").mkdir()
    shutil.copy(edge / inputs[-1],app / inputs[-1])
    for name, output in [("mvs_probe",app),("sorting_vision",app / "vision")]:
        binary = Path(args.native) / name
        header = binary.read_bytes()[:20]
        if header[:6] != b'\x7fELF\x02\x01' or header[18:20] != b'\xb7\x00':
            sys.exit("Expected ARM64 ELF: " + name)
        shutil.copy(binary, output / name)
    for name in ("launch","update"):
        shutil.copy(Path(__file__).with_name(name),app / name)
    (app / "VERSION").write_text(args.tag + "\n" + args.revision + "\n")
    if args.target == "noble":
        (app / "TARGET").write_text("ubuntu-24.04-arm64-cpython312\n")
    with tarfile.open(dest, "x:gz") as archive:
        for entry in sorted(app.iterdir()):
            archive.add(entry,arcname=entry.name)
Path(str(dest)+".sha256").write_text(hashlib.sha256(dest.read_bytes()).hexdigest()+"  "+dest.name+"\n")
