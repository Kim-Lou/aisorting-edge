"""Pack model-free ARM64 executables, Qt resources and CPython 3.8 bytecode on a build host."""
import argparse
import hashlib
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
for option in ("native", "python38", "rcc", "tag", "revision", "output"):
    parser.add_argument("--" + option, required=True)
args = parser.parse_args()
edge = Path(__file__).resolve().parents[3]
dest = Path(args.output).resolve()
with tempfile.TemporaryDirectory() as folder:
    root = Path(folder)
    app = root / "app"
    (app / "vision").mkdir(parents=True)
    for src in ("main", "edge_client", "edge_backend", "vision_preview", "station", "sealed_vision"):
        path = (Path(__file__).parent if src == "sealed_vision" else edge) / (src + ".py")
        subprocess.run([args.python38, "-c",
            "import py_compile,sys; assert sys.version_info[:2]==(3,8); py_compile.compile(*sys.argv[1:],doraise=True)",
            str(path), str(app / (src + ".pyc")), src + ".py"], check=True)
    inputs = ["Main.qml", "MaterialIcon.qml", "assets/qinglv.png"]
    import xml.etree.ElementTree as xml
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
    with tarfile.open(dest, "x:gz") as archive:
        for entry in sorted(app.iterdir()):
            archive.add(entry,arcname=entry.name)
Path(str(dest)+".sha256").write_text(hashlib.sha256(dest.read_bytes()).hexdigest()+"  "+dest.name+"\n")
