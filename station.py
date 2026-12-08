import configparser
import json
import hashlib
import hmac
import os
import sys
from pathlib import Path

from PySide6.QtCore import QObject, Property, QSettings, QTimer, QUrl, Signal, Slot


ITEMS = "塑料瓶 塑料管 塑料盖/盒 塑料袋/膜 纸皮 木板 利乐包 易拉罐 泡沫 布条 气泡袋 纸塑袋 编织袋 网格布 隔音棉".split()
MATERIALS = "PE PET PP PVC PS".split()


class Station(QObject):
    changed = Signal()

    def __init__(self, settings, debug_settings=False):
        super().__init__()
        self.vision_only = os.getenv("AI_SORTING_VISION_ONLY") == "1"
        self.debug_settings = debug_settings
        self.store = settings
        self.scenario = str(settings.value("station/scenario", "正常"))
        self.active = dict(scenario=self.scenario, camera="192.168.1.10",
                           sense="视觉感知", sorter="单机械臂", nir="", second="", valve="", robot="192.168.1.20", calibration="SIM-XY-01", revision=1)
        self.active.update(json.loads(settings.value("station/active", "{}")))
        self.draft = dict(self.active, **json.loads(settings.value("station/draft", "{}")))
        self.hardware_initialized = False
        # Normalize station definitions saved by earlier clients.
        legacy_modules = {"RGB 相机": "视觉感知", "RGB 相机＋高光谱": "视觉感知＋光谱感知",
                          "单臂": "单机械臂", "双臂": "双机械臂", "喷阀": "高速喷阀"}
        for definition in (self.active, self.draft):
            for key in ("sense", "sorter"):
                definition[key] = legacy_modules.get(definition[key], definition[key])
            definition["name"] = definition["sense"] + "＋" + definition["sorter"]
        self.name, self.scenario = self.active["name"], self.active["scenario"]
        self.confirmed = False
        self.discovered = False
        self.auth = False
        self.upgrading = False
        self.phase = "初始化中"
        self.step = 0
        self.total = 0
        self.message = ""
        self.tracking_ready = False
        self.running_target = None
        self.refreshModel()
        self.clock = QTimer(self)
        self.clock.setInterval(900)
        self.clock.timeout.connect(self.advance)
        QTimer.singleShot(350, self.initialize)

    @Property("QVariantMap", notify=changed)
    def view(self):
        return dict(initialized=self.hardware_initialized, trackingReady=self.tracking_ready, visionOnly=self.vision_only, name=self.name, scenario=self.scenario, phase=self.phase,
                    step=self.step, total=self.total, auth=self.auth,
                    enrolled=self.store.value("security/format") == "pin6",
                    legacy=self.store.contains("security/hash") and self.store.value("security/format") != "pin6" and not self.upgrading, message=self.message,
                    debugSettings=self.debug_settings, confirmed=self.confirmed, discovered=self.discovered, items=ITEMS, supportedItems=self.supported_items, materials=MATERIALS, target=self.running_target or self.target, hasNir=self.has_nir, active=self.active, draft=self.draft)

    @Slot()
    def initialize(self):
        self.phase = "待初始化" if not self.hardware_initialized else {"相机离线": "相机离线", "缺少标定": "待标定"}.get(self.scenario, "就绪")
        self.changed.emit()

    @Slot(result=bool)
    def openDebugSettings(self):
        if not self.debug_settings or self.phase in ("运行中", "停止中"):
            return False
        self.auth = True
        self.message = ""
        self.changed.emit()
        return True

    @Slot(str, result=bool)
    def unlock(self, password):
        if self.phase in ("运行中", "停止中"):
            return False
        enrolled = self.store.contains("security/hash") and not self.upgrading
        legacy = enrolled and self.store.value("security/format") != "pin6"
        if not legacy and not (len(password) == 6 and password.isascii() and password.isdigit()):
            self.message = "请输入六位数字"
        else:
            salt = bytes.fromhex(self.store.value("security/salt")) if enrolled else os.urandom(16)
            digest = hashlib.pbkdf2_hmac("sha256", password.encode(), salt, 600000).hex()
            if enrolled and not hmac.compare_digest(self.store.value("security/hash"), digest):
                self.message = "密码错误，请重试"
            elif legacy:
                self.upgrading = True
                self.message = "请设置六位数字密码"
            else:
                if not enrolled:
                    self.store.setValue("security/salt", salt.hex())
                    self.store.setValue("security/hash", digest)
                    self.store.setValue("security/format", "pin6")
                    self.store.sync()
                self.auth = True
                self.upgrading = False
                self.message = ""
        self.changed.emit()
        return self.auth

    @Slot()
    def lock(self):
        self.confirmed = self.discovered = False
        self.upgrading = False
        self.auth = False
        self.message = ""
        self.changed.emit()

    @Slot("QVariantMap", result=str)
    def saveDraft(self, values):
        if not self.auth:
            return "请先验证设置密码"
        draft = {key: str(values.get(key, "")).strip()
                 for key in ("camera", "robot", "calibration", "scenario", "sense", "sorter", "nir", "second", "valve")}
        if draft["sense"] not in ("视觉感知", "视觉感知＋光谱感知") or draft["sorter"] not in ("单机械臂", "双机械臂", "高速喷阀"):
            return "请选择有效的感知模块和分选模块"
        if draft["scenario"] not in ("正常", "相机离线", "控制柜离线", "缺少标定"):
            return "未知的模拟场景"
        draft["name"] = draft["sense"] + "＋" + draft["sorter"]
        self.confirmed = True
        self.discovered = False
        self.hardware_initialized = False
        self.phase = "待初始化"
        self.store.setValue("station/draft", json.dumps(draft))
        self.store.sync()
        self.draft = draft
        self.changed.emit()
        return ""

    def checks(self):
        d = self.draft
        extra = []
        if d["sense"] == "视觉感知＋光谱感知":
            extra.append(("高光谱设备", bool(d["nir"])))
        if d["sorter"] == "高速喷阀":
            extra.append(("阀板接口", bool(d["valve"])))
        else:
            extra.append(("主臂控制柜", d["scenario"] != "控制柜离线"))
            if d["sorter"] == "双机械臂":
                extra.append(("第二臂控制柜", bool(d["second"])))
        return extra + [("视觉感知", bool(d["camera"]))]

    @Slot(result=str)
    def inspectDraft(self):
        if not self.auth or not self.confirmed:
            return "请先确认工位定义"
        if not self.debug_settings or self.vision_only:
            return "实机请执行硬件初始化"
        d = self.draft
        d["camera"] = "" if d["scenario"] == "相机离线" else "192.168.1.10"
        results = ["视觉感知 · " + (d["camera"] if d["camera"] else "未发现")]
        if d["sorter"] == "单机械臂":
            d["robot"] = "" if d["scenario"] == "控制柜离线" else "192.168.1.20"
            results.append("单机械臂 · " + (d["robot"] if d["robot"] else "未发现控制柜"))
        elif d["sorter"] == "双机械臂":
            online = d["scenario"] != "控制柜离线"
            d["robot"], d["second"] = ("SIM-ARM-A", "SIM-ARM-B") if online else ("", "")
            results.append("双机械臂 · " + ("模拟控制柜 A、B 在线" if online else "未发现控制柜"))
        else:
            d["valve"] = "SIM-VALVE" if d["scenario"] != "控制柜离线" else ""
            results.append("高速喷阀 · " + ("模拟阀板在线" if d["valve"] else "未发现阀板"))
        if d["sense"] != "视觉感知":
            d["nir"] = "SIM-NIR"
            results.append("光谱感知 · 模拟设备在线")
        self.discovered = all(ok for _, ok in self.checks())
        self.changed.emit()
        if not self.discovered:
            return "模拟初始化失败 · " + "；".join(results)
        return self.activateDraft() + " · " + "；".join(results)

    @Slot(result=str)
    def activateDraft(self):
        if not self.auth:
            return "请先验证设置密码"
        if not self.confirmed or not self.discovered:
            return "请先确认定义并检测硬件"
        if not self.debug_settings or self.vision_only:
            return "等待实机模块反馈"
        if not all(ok for _, ok in self.checks()):
            return "初始化失败，请检查草稿。当前生效配置继续使用。"
        active = dict(self.draft, revision=self.active["revision"] + 1)
        self.store.setValue("station/active", json.dumps(active))
        self.store.sync()
        self.hardware_initialized = True
        self.active = active
        self.load_target()
        self.name, self.scenario = active["name"], active["scenario"]
        self.initialize()
        return "模拟硬件初始化成功 · 版本 " + str(active["revision"])

    @property
    def has_nir(self):
        return self.active["sense"] == "视觉感知＋光谱感知"

    @Slot()
    def refreshModel(self):
        if self.running_target is not None:
            return
        settings = QSettings("AI-Sorting", "Edge")
        settings.sync()
        selected = settings.value("vision/model", "")
        vision = Path(__file__).parent / "vision"
        ini = Path(os.getenv("AI_SORTING_VISION_INI") or vision / "config.ini")
        if selected in ("model-n-1024-robotic", "model-n-1024-robotic-final"):
            ini = Path(os.getenv("AI_SORTING_PRIVATE_ASSETS") or vision) / "models/robotic-labels.ini"
        config = configparser.ConfigParser(interpolation=None)
        targets = {"plasticbottle": "塑料瓶", "aluminumcan": "易拉罐", "tetrapak": "利乐包"}
        self.supported_items = []
        try:
            config.read(ini, encoding="utf-8-sig")
            names = {config.get("model", f"class_btn/{i}/name")
                     for i in range(1, config.getint("model", "class_btn/size") + 1)}
            available = {targets.get(name, name) for name in names}
            self.supported_items = [item for item in ITEMS if item in available]
        except (ValueError, configparser.Error):
            pass
        self.load_target()
        self.changed.emit()

    def load_target(self):
        self.target_key = "targets/nir" if self.has_nir else "targets/rgb"
        self.target = json.loads(self.store.value(self.target_key, '{"items":[],"materials":[]}'))

        self.target["items"] = [item for item in self.target["items"] if item in self.supported_items]

    @Slot("QStringList", "QStringList", result=bool)
    def applyTarget(self, items, materials):
        if self.phase != "就绪" or self.auth:
            return False
        if not items or not set(items) <= set(self.supported_items) or not set(materials) <= set(MATERIALS):
            return False
        if materials and not self.has_nir:
            return False
        self.target = {"items": [v for v in ITEMS if v in items],
                       "materials": [v for v in MATERIALS if v in materials]}
        self.store.setValue(self.target_key, json.dumps(self.target))
        self.store.sync()
        self.changed.emit()
        return True

    @Slot()
    def start(self):
        if not self.hardware_initialized or not self.tracking_ready or self.vision_only or self.phase != "就绪" or self.auth or not self.target["items"]:
            return
        self.running_target = {key: list(values) for key, values in self.target.items()}
        self.phase, self.step = "运行中", 0
        self.clock.start()
        self.changed.emit()

    @Slot()
    def stop(self):
        if self.phase == "运行中":
            self.phase = "停止中"
            self.changed.emit()

    @Slot()
    def advance(self):
        if self.phase == "停止中":
            self.clock.stop()
            self.running_target = None
            self.phase, self.step = "就绪", 0
        elif self.phase == "运行中":
            self.step = (self.step + 1) % 4
            if self.step == 3:
                self.total += 1
        self.changed.emit()


