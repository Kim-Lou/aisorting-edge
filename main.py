import sys
from pathlib import Path

from PySide6.QtCore import QResource, QTimer, QUrl
from PySide6.QtGui import QGuiApplication, QIcon
from PySide6.QtQml import QQmlApplicationEngine

from edge_client import EdgeClient


if __name__ == "__main__":
    app = QGuiApplication(sys.argv)
    app.setWindowIcon(QIcon(str(Path(__file__).parent / "assets/qinglv.png")))
    app.setApplicationDisplayName("AI-Sorting Edge")
    station = EdgeClient("--sim-debug" in sys.argv)
    app.aboutToQuit.connect(station.close)
    engine = QQmlApplicationEngine()
    engine.rootContext().setContextProperty("station", station)
    resources = Path(__file__).with_name("edge-ui.rcc")
    if resources.exists():
        if not QResource.registerResource(str(resources)):
            sys.exit("Cannot load Edge UI resources")
        engine.load(QUrl("qrc:/Main.qml"))
    else:
        engine.load(QUrl.fromLocalFile(str(Path(__file__).with_name("Main.qml").resolve())))
    if "--deployment-check" in sys.argv:
        def check_backend():
            app.exit(0 if station.snapshot.get("connected") else 1)
        QTimer.singleShot(1500, check_backend)
    status = app.exec() if engine.rootObjects() else 1
    del engine  # Destroy QML bindings before their station context.
    sys.exit(status)
