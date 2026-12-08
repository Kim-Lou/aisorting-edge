"""Export only the legacy vision sections and bind them to the chosen RKNN."""
import argparse
import configparser
import hashlib
import ipaddress
import os
from pathlib import Path
import tempfile


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("ini", type=Path)
    cli.add_argument("output", type=Path)
    cli.add_argument("--model", type=Path)
    args = cli.parse_args()
    src = configparser.ConfigParser(interpolation=None)
    src.optionxform = str
    with args.ini.open(encoding="utf-8-sig") as f:
        src.read_file(f)
    model = args.model.resolve() if args.model else Path(src["model"]["path"])
    if not model.is_absolute():
        model = args.ini.resolve().parent / model
    if not model.is_file() or not model.stat().st_size:
        cli.error(f"model missing: {model}; supply the original deployed RKNN with --model")
    ipaddress.IPv4Address(src["camera"]["ip"])
    count = src.getint("model", "class_btn/size")
    ids = set()
    for i in range(1, count + 1):
        class_id = src.getint("model", f"class_btn/{i}/id")
        label = src["model"][f"class_btn/{i}/name"].strip()
        if class_id < 0 or class_id in ids or not label:
            cli.error(f"invalid label entry {i}")
        ids.add(class_id)
    if not ids:
        cli.error("empty model label table")
    out = configparser.ConfigParser(interpolation=None)
    out.optionxform = str
    for section in ("camera", "model", "yolo", "pipeline"):
        out[section] = dict(src[section])
    out["model"]["path"] = str(model.resolve())
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile("w", dir=args.output.parent, delete=False, encoding="utf-8") as f:
        out.write(f, space_around_delimiters=False)
    os.replace(f.name, args.output)
    print(f"camera={src['camera']['ip']} labels={count} model={model}")
    print("RKNN SHA256", hashlib.sha256(model.read_bytes()).hexdigest())


if __name__ == "__main__":
    main()
