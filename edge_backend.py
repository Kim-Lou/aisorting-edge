"""Local edge worker. One private stdio connection per client."""
import ipaddress
import json
import os
import sys
from pathlib import Path

from PySide6.QtCore import QCoreApplication, QProcess, QSettings, QSocketNotifier, QTimer
from station import Station
from vision_preview import VisionPreview


def send(payload):
    print(json.dumps(payload, ensure_ascii=False), flush=True)


app = QCoreApplication(sys.argv)
station = Station(QSettings("AI-Sorting", "Edge Simulator"),
                  sys.platform == "darwin" and "--sim-debug" in sys.argv)
vision = VisionPreview()
diagnostic = "尚未检测硬件"
probe = QProcess()
probe_timeout = QTimer()
probe_timeout.setSingleShot(True)
probe_timeout.timeout.connect(probe.kill)
commands = {name: getattr(station, name) for name in (
    "openDebugSettings", "unlock", "lock", "saveDraft", "inspectDraft",
    "refreshModel", "activateDraft", "applyTarget", "start", "stop")}


def publish():
    send({"state": dict(station.view, connected=True, diagnostic=diagnostic, modelOptions=vision.modelOptions, modelIndex=vision.modelIndex, trackingParams=vision.parameters())})


def publish_frame():
    ready = vision.view["trackingReady"]
    if ready != station.tracking_ready:
        station.tracking_ready = ready
        publish()
    send({"vision": vision.view})


def select_model(index):
    if station.auth and station.hardware_initialized and station.running_target is None:
        vision.selectModel(index)
        station.refreshModel()


def save_tracking(iou, miss, updates):
    if not station.auth or not station.hardware_initialized or station.running_target is not None:
        return False
    ok = vision.save_parameters(iou, miss, updates)
    publish()
    return ok


commands.update(selectModel=select_model, saveTracking=save_tracking)
vision.changed.connect(publish_frame)
app.aboutToQuit.connect(vision.stop)


def probe_finished(code, status):
    global diagnostic
    probe_timeout.stop()
    output = bytes(probe.readAllStandardOutput()).decode(errors="replace").strip()
    devices = []
    for line in output.splitlines():
        try:
            ip = ipaddress.IPv4Address(line.split()[-1])
        except (ValueError, IndexError):
            continue
        devices.append("视觉感知 · " + str(ip))
    result = "；".join(devices) or "未发现视觉感知设备"
    diagnostic = (result if code == 0 else "视觉感知枚举失败") + "；" + pending_modules
    publish()


probe.finished.connect(probe_finished)


pending_modules = ""


def inspect_hardware():
    global diagnostic, pending_modules
    if not station.auth or not station.confirmed:
        return "请先确认工位定义"
    if probe.state() != QProcess.NotRunning:
        return diagnostic
    pending_modules = station.draft["sorter"] + "硬件反馈待接入"
    if station.draft["sense"] == "视觉感知＋光谱感知":
        pending_modules += "；光谱感知硬件反馈待接入"
    vision.start()
    helper = Path(__file__).with_name("mvs_probe")
    if not os.access(helper, os.X_OK):
        diagnostic = "视觉感知枚举工具未安装；" + pending_modules
    else:
        diagnostic = "正在枚举本机 GigE 相机"
        probe.start(str(helper), [])
        probe_timeout.start(10000)
    publish()
    return diagnostic


commands["inspectHardware"] = inspect_hardware
buffer = bytearray()


def receive():
    chunk = os.read(0, 65536)
    if not chunk:
        app.quit()
        return
    buffer.extend(chunk)
    while b"\n" in buffer:
        line, _, rest = buffer.partition(b"\n")
        buffer[:] = rest
        request = json.loads(line)
        result = commands[request["method"]](*request["args"])
        send({"id": request["id"], "result": result})


reader = QSocketNotifier(0, QSocketNotifier.Read)
reader.activated.connect(receive)
station.changed.connect(publish)
publish()
app.exec()
