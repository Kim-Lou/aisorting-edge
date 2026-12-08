import json
import sys
from pathlib import Path

from PySide6.QtCore import QObject, Property, QProcess, Signal, Slot, QElapsedTimer


class EdgeClient(QObject):
    changed = Signal()
    frameChanged = Signal()

    def __init__(self, debug):
        super().__init__()
        self.snapshot = {"phase": "边缘后台离线", "connected": False, "target": {"items": [], "materials": []},
                         "active": {}, "draft": {}, "items": [], "materials": []}
        self.frame = {"image": "", "labels": [], "status": "等待视觉后台"}
        self.serial = 0
        self.replies = {}
        self.worker = QProcess(self)
        self.worker.readyReadStandardOutput.connect(self.read)
        self.worker.finished.connect(self.offline)
        args = [str(Path(__file__).with_name("edge_backend" + Path(__file__).suffix))]
        self.worker.start(sys.executable, args + (["--sim-debug"] if debug else []))
        if self.worker.waitForStarted(3000):
            self.worker.waitForReadyRead(3000)
            self.read()

    @Property("QVariantMap", notify=changed)
    def view(self):
        return self.snapshot

    @Property("QVariantMap", notify=frameChanged)
    def visionFrame(self):
        return self.frame

    @Slot(int)
    def selectModel(self, index):
        self.call("selectModel", [index], None)

    @Slot(float, int, int, result=bool)
    def saveTracking(self, iou, miss, updates):
        return self.call("saveTracking", [iou, miss, updates], False)

    def read(self):
        while self.worker.canReadLine():
            msg = json.loads(bytes(self.worker.readLine()))
            if "vision" in msg:
                self.frame = msg["vision"]
                self.frameChanged.emit()
            elif "state" in msg:
                self.snapshot = msg["state"]
                self.changed.emit()
            else:
                self.replies[msg["id"]] = msg["result"]

    def offline(self, *args):
        self.frame = {"image": "", "labels": [], "status": "视觉后台已断开"}
        self.frameChanged.emit()
        self.snapshot.update(trackingReady=False, connected=False, phase="边缘后台离线", auth=False, diagnostic="后台已断开")
        self.changed.emit()

    def close(self):
        self.worker.closeWriteChannel()
        if not self.worker.waitForFinished(1000):
            self.worker.kill()
            self.worker.waitForFinished(1000)

    def call(self, method, args, fallback):
        if not self.snapshot.get("connected"):
            return fallback
        self.serial += 1
        index = self.serial
        payload = {"method": method, "args": args, "id": index}
        self.worker.write(json.dumps(payload).encode() + b"\n")
        timer = QElapsedTimer()
        timer.start()
        while index not in self.replies and self.worker.state() != QProcess.NotRunning:
            remaining = 2000 - timer.elapsed()
            if remaining <= 0:
                break
            self.worker.waitForReadyRead(remaining)
            self.read()
        if index not in self.replies:
            self.worker.kill()
            self.offline()
            return fallback
        return self.replies.pop(index)

    @Slot()
    def refreshModel(self):
        self.call("refreshModel", [], None)

    @Slot(result=bool)
    def openDebugSettings(self):
        return self.call("openDebugSettings", [], False)

    @Slot(str, result=bool)
    def unlock(self, password):
        return self.call("unlock", [password], False)

    @Slot()
    def lock(self):
        return self.call("lock", [], None)

    @Slot("QVariantMap", result=str)
    def saveDraft(self, values):
        return self.call("saveDraft", [values], "后台无响应")

    @Slot(result=str)
    def inspectDraft(self):
        return self.call("inspectDraft", [], "后台无响应")

    @Slot(result=str)
    def inspectHardware(self):
        return self.call("inspectHardware", [], "后台无响应")

    @Slot(result=str)
    def activateDraft(self):
        return self.call("activateDraft", [], "后台无响应")

    @Slot("QStringList", "QStringList", result=bool)
    def applyTarget(self, items, materials):
        return self.call("applyTarget", [items, materials], False)

    @Slot()
    def start(self):
        return self.call("start", [], None)

    @Slot()
    def stop(self):
        return self.call("stop", [], None)
