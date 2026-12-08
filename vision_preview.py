import configparser
import tempfile
import sys
import json
import os
from pathlib import Path

from PySide6.QtCore import QObject, Property, QProcess, QSettings, QTimer, Signal, Slot


class VisionPreview(QObject):
    changed = Signal()
    selectionChanged = Signal()
    models = ("model-n-1024-robotic", "model-n-1024-robotic-final")

    def __init__(self):
        super().__init__()
        self.settings = QSettings("AI-Sorting", "Edge")
        self.selection = self.settings.value("vision/model", "")
        if self.selection not in self.models:
            self.selection = ""
        self.temp = tempfile.TemporaryDirectory(prefix="ai-sorting-vision-")
        self.worker = QProcess(self)
        self.worker.readyReadStandardOutput.connect(self.receive)
        self.worker.readyReadStandardError.connect(self.read_error)
        self.worker.errorOccurred.connect(lambda *_: self.reset("视觉进程未启动或已退出"))
        self.worker.finished.connect(lambda *_: self.reset(self.last_error or "视觉进程已退出"))
        self.stale = QTimer(self)
        self.stale.setSingleShot(True)
        self.stale.timeout.connect(lambda: self.reset("等待新的识别帧"))
        self.last_error = ""
        self.reset("等待连接")

    def read_error(self):
        lines = bytes(self.worker.readAllStandardError()).decode(errors="replace").strip().splitlines()
        if lines:
            self.last_error = lines[-1][:180]

    def reset(self, message):
        self.data = dict(image="", labels=[], tracks=[], trackingReady=False, status=message)
        self.changed.emit()

    @Property("QVariantMap", notify=changed)
    def view(self):
        return self.data

    @Property("QStringList", constant=True)
    def modelOptions(self):
        return ["部署配置", *self.models]

    @Property(int, notify=selectionChanged)
    def modelIndex(self):
        return self.models.index(self.selection) + 1 if self.selection else 0

    @Slot(int)
    def selectModel(self, index):
        if index == self.modelIndex or not 0 <= index <= len(self.models):
            return
        self.stop()
        self.selection = self.models[index - 1] if index else ""
        self.settings.setValue("vision/model", self.selection)
        self.settings.sync()
        self.selectionChanged.emit()
        self.start()

    def source_config(self):
        path = Path(os.getenv("AI_SORTING_VISION_INI") or Path(__file__).parent / "vision/config.ini")
        cfg = configparser.ConfigParser(interpolation=None)
        cfg.optionxform = str
        with path.open(encoding="utf-8-sig") as stream:
            cfg.read_file(stream)
        return cfg, path

    def parameters(self):
        try:
            cfg, _ = self.source_config()
        except (OSError, configparser.Error, UnicodeError):
            cfg = configparser.ConfigParser()
        defaults = {"iou_threshold": 0.30, "miss_frames_x": 2, "update_frames_y": 10}
        return {key: type(default)(self.settings.value("tracking/" + key,
                    cfg.get("pipeline", key, fallback=str(default)))) for key, default in defaults.items()}

    def save_parameters(self, iou, miss, updates):
        if not 0 < iou <= 1 or not 1 <= miss <= 1000 or not 1 <= updates <= 1000:
            return False
        for key, value in zip(("iou_threshold", "miss_frames_x", "update_frames_y"), (iou, miss, updates)):
            self.settings.setValue("tracking/" + key, value)
        self.settings.sync()
        self.stop()
        self.start()
        return True

    @Slot()
    def start(self):
        if self.worker.state() != QProcess.NotRunning:
            return
        program = Path(__file__).parent / "vision" / "sorting_vision"
        config = os.getenv("AI_SORTING_VISION_INI", "")
        if not program.is_file() or not Path(config).is_file():
            self.reset("待接入 K8C 视觉进程及相机配置")
            return
        self.last_error = ""
        self.reset("等待相机与模型返回首帧")
        try:
            cfg, source = self.source_config()
            cfg["model"]["path"] = str((source.parent / cfg["model"]["path"]).resolve())
            for key, value in self.parameters().items():
                cfg.set("pipeline", key, str(value))
            effective = Path(self.temp.name) / "vision.ini"
            with effective.open("w", encoding="utf-8") as stream:
                cfg.write(stream, space_around_delimiters=False)
        except (OSError, KeyError, ValueError, configparser.Error) as error:
            self.reset("视觉配置无效：" + str(error))
            return
        arguments = [str(effective)]
        assets = os.getenv("AI_SORTING_PRIVATE_ASSETS")
        if assets:
            loader = Path(__file__).with_name("sealed_vision.pyc")
            self.worker.start(sys.executable, [str(loader), str(program), str(effective), self.selection])
            return
        if self.selection:
            weight = program.parent / "models" / (self.selection + ".rknn")
            if not weight.is_file():
                self.reset("找不到模型文件：" + weight.name)
                return
            arguments.extend(["--model", str(weight.resolve())])
        self.worker.start(str(program), arguments)

    def receive(self):
        packet = None
        while self.worker.canReadLine():
            line = bytes(self.worker.readLine())
            if line.startswith(b"EDGE_FRAME "):
                try:
                    packet = json.loads(line[11:])
                except ValueError:
                    continue
        if packet and packet.get("jpeg"):
            self.data = dict(image="data:image/jpeg;base64," + packet["jpeg"],
                             labels=packet["labels"], tracks=packet.get("tracks", []), trackingReady=packet.get("trackingReady") is True, status="相机识别")
            self.changed.emit()
            self.stale.start(5000)

    @Slot()
    def stop(self):
        self.stale.stop()
        if self.worker.state() != QProcess.NotRunning:
            self.worker.terminate()
            if not self.worker.waitForFinished(500):
                self.worker.kill()
                self.worker.waitForFinished(500)
        self.reset("等待连接")
