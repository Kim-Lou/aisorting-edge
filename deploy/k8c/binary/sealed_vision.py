"""Load the provisioned RKNN into anonymous RAM before starting the vision worker."""
import configparser
import io
import os
from pathlib import Path
import sys

from cryptography.hazmat.primitives.ciphers.aead import AESGCM


def memory_file(name, data):
    fd = os.memfd_create(name, 0)
    with os.fdopen(os.dup(fd), "wb") as stream:
        stream.write(data)
    os.lseek(fd, 0, os.SEEK_SET)
    os.set_inheritable(fd, True)
    return "/proc/self/fd/" + str(fd)


def main():
    program, ini, selection = sys.argv[1:]
    assets = Path(os.environ["AI_SORTING_PRIVATE_ASSETS"])
    cfg = configparser.ConfigParser(interpolation=None)
    cfg.optionxform = str
    with open(ini, encoding="utf-8-sig") as stream:
        cfg.read_file(stream)
    name = selection or Path(cfg["model"]["path"]).stem
    if Path(name).name != name:
        raise ValueError("invalid model name")
    blob = (assets / "models" / (name + ".enc")).read_bytes()
    key = (assets / "model.key").read_bytes()
    model = AESGCM(key).decrypt(blob[:12], blob[12:], name.encode())
    cfg["model"]["path"] = memory_file("rknn", model)
    output = io.StringIO()
    cfg.write(output, space_around_delimiters=False)
    config = memory_file("vision-config", output.getvalue().encode())
    if os.environ.get("AI_SORTING_VERIFY_MODEL") == "1":
        print("Authenticated model:", name)
        return
    os.execv(program, [program, config])


if __name__ == "__main__":
    main()
