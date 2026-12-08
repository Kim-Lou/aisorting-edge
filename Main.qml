import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

ApplicationWindow {
    id: win
    visible: true
    width: 1280; height: 800
    minimumWidth: 680; minimumHeight: 560
    title: "AI-Sorting Edge · 模拟工位"
    readonly property color panel: "#1c1c1e"
    readonly property color lineColor: "#3a3a3c"
    readonly property color ink: "#f5f5f7"
    readonly property color mutedInk: "#bcbcc2"
    color: s.auth ? "#f4f5f3" : "#000000"
    font.family: "PingFang SC"
    // CPT-101M-KBCBZ02: 60 native pixels span about 10.2 mm at 1:1 scaling.
    readonly property int touchHeight: width >= 1100 && height >= 700 ? 60 : 48
    property var s: station.view
    readonly property string executor: s.active.sorter || "执行设备"
    property bool edited: true
    function loadSettings() {
        sense.currentIndex = sense.find(s.draft.sense)
        sorter.currentIndex = sorter.find(s.draft.sorter)
        scenario.currentIndex = scenario.find(s.draft.scenario)
        edited = false
        saved.text = ""
        loadTracking()
    }
    function loadTracking() {
        if (!s.trackingParams) return
        overlap.value = Math.round(s.trackingParams.iou_threshold * 100)
        missing.value = s.trackingParams.miss_frames_x
        updates.value = s.trackingParams.update_frames_y
    }
    function persistDraft() {
        let error = station.saveDraft({sense: sense.currentText, sorter: sorter.currentText, calibration: s.draft.calibration || "SIM-XY-01", scenario: scenario.currentText})
        saved.text = error
        return error === ""
    }
    function summary(items, materials) {
        return (items.length ? items.join("、") : "请选择分选物料") +
               (s.hasNir ? " · " + (materials.length ? materials.join(" 或 ") : "不限材质") : "")
    }
    property var steps: ["已定位", "已接收", "夹持确认", "放料完成"]
    component Action: Button {
        id: btn
        property bool primary: false
        hoverEnabled: true
        implicitHeight: win.touchHeight; implicitWidth: 116
        contentItem: Text { text: btn.text; color: btn.primary ? "white" : "#222"; horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter; font.pixelSize: 15; font.weight: btn.primary ? Font.DemiBold : Font.Medium }
        background: Rectangle { radius: 9; color: btn.primary ? (btn.hovered ? "#353938" : "#191c1b") : (btn.hovered ? "#edf0ed" : "white"); border.width: btn.visualFocus ? 2 : 1; border.color: btn.visualFocus ? "#475948" : btn.primary ? color : "#ccd1cd" }
        opacity: enabled ? (down ? 0.7 : 1) : 0.38
    }
    component ConsoleAction: Action {
        id: control
        property bool stopAction: false
        readonly property bool emphasizedAction: primary || stopAction
        implicitWidth: emphasizedAction ? (win.width >= 960 ? 166 : 130) : 116
        readonly property color foreground: emphasizedAction && !enabled ? (stopAction ? "#ff999e" : "#76efa6") : primary ? "#082415" : win.ink
        contentItem: Item {
            Row {
                anchors.centerIn: parent
                spacing: win.width >= 960 ? 12 : 7
                Canvas {
                    visible: control.emphasizedAction
                    width: win.width >= 960 ? 28 : 22; height: width
                    anchors.verticalCenter: parent.verticalCenter
                    property color ink: control.foreground
                    onInkChanged: requestPaint()
                    onPaint: {
                        const ctx = getContext("2d")
                        ctx.clearRect(0, 0, width, height)
                        ctx.fillStyle = ink
                        if (control.stopAction) {
                            ctx.fillRect(2, 2, width - 4, height - 4)
                        } else {
                            ctx.beginPath()
                            ctx.moveTo(3, 1)
                            ctx.lineTo(width - 1, height / 2)
                            ctx.lineTo(3, height - 1)
                            ctx.closePath()
                            ctx.fill()
                        }
                    }
                }
                Text {
                    anchors.verticalCenter: parent.verticalCenter
                    text: control.text; color: control.foreground
                    font.pixelSize: control.emphasizedAction ? 18 : 15
                    font.weight: control.emphasizedAction ? Font.Bold : Font.DemiBold
                }
            }
        }
        background: Rectangle {
            radius: 9
            color: control.emphasizedAction ? (control.stopAction ? (control.enabled ? "#c51932" : "#391b20") : (control.enabled ? "#24dc76" : "#142f20")) :
                   control.hovered && control.enabled ? "#38383a" : "#2c2c2e"
            border.width: control.visualFocus ? 2 : 1
            border.color: control.visualFocus ? win.ink : control.emphasizedAction && !control.enabled ? control.foreground : win.lineColor
        }
        opacity: enabled ? (down ? 0.78 : 1) : emphasizedAction ? 1 : 0.58
    }
    ColumnLayout {
        anchors.fill: parent; anchors.margins: 20; spacing: 14
        Rectangle { color: win.panel; radius: 12; Layout.fillWidth: true; implicitHeight: 64
        RowLayout {
            anchors.fill: parent; anchors.leftMargin: 18; anchors.rightMargin: 10; spacing: 14
            Image { source: "assets/qinglv.png"; Layout.preferredWidth: 40; Layout.preferredHeight: 40; fillMode: Image.PreserveAspectFit; mipmap: true; Accessible.name: "Qinglv" }
            Label { color: "white"; text: "AI-Sorting Edge"; font.pixelSize: win.width < 800 ? 20 : 24; font.bold: true }
            Label { color: win.mutedInk; text: s.name; Layout.fillWidth: true; elide: Text.ElideRight }
            Label { color: win.mutedInk; text: s.visionOnly ? "只读视觉联调" : s.debugSettings ? "模拟调试 · 免密" : "模拟工位" }
            ConsoleAction { text: s.auth ? "退出设置" : "设置"; enabled: !["运行中","停止中"].includes(s.phase); onClicked: { if(s.auth) { if(win.edited) discard.open(); else station.lock() } else if (s.debugSettings && station.openDebugSettings()) win.loadSettings(); else login.open() } }
        }
        }
        ColumnLayout {
            visible: !s.auth; Layout.fillHeight: true; Layout.fillWidth: true; spacing: 14
            RowLayout {
                Layout.fillWidth: true; Layout.fillHeight: true; spacing: 14
                Rectangle {
                    Layout.fillWidth: true; Layout.fillHeight: true
                    color: "#101012"; border.color: win.lineColor; radius: 12; clip: true
                    Image { anchors.fill: parent; anchors.margins: 6; cache: false; source: station.visionFrame.image; fillMode: Image.PreserveAspectFit }
                    Label { visible: !station.visionFrame.image; anchors.centerIn: parent; width: parent.width-24; wrapMode: Text.Wrap; horizontalAlignment: Text.AlignHCenter; text: station.visionFrame.status; color: "white" }
                    Label { visible: station.visionFrame.image.length > 0; anchors.bottom: parent.bottom; width: parent.width; padding: 8; color: "white"; elide: Text.ElideRight; background: Rectangle {color:"#dd141416"} text: station.visionFrame.labels.length ? station.visionFrame.labels.join("   ·   ") : "本帧未检出目标" }
                }
                Rectangle {
                    Layout.preferredWidth: win.width < 800 ? 190 : 246; Layout.fillHeight: true
                    radius: 12; color: win.panel; border.color: win.lineColor
                    ColumnLayout {
                        anchors.fill: parent; anchors.margins: 18; spacing: 8
                        Label { text: "工位状态"; color: win.mutedInk }
                        RowLayout {
                            spacing: 9
                            Rectangle {
                                implicitWidth: 10; implicitHeight: 10; radius: 5
                                color: s.phase === "运行中" || s.phase === "就绪" ? "#a6d6b2" :
                                       s.phase === "初始化中" || s.phase === "停止中" ? "#eac07c" : "#efa998"
                            }
                            Label { color: win.ink; text: s.phase; font.pixelSize: 27; font.bold: true }
                        }
                        Rectangle { Layout.fillWidth: true; height: 1; color: win.lineColor }
                        Label { Layout.topMargin: 8; text: "执行设备"; color: win.mutedInk }
                        Label { color: win.ink; text: win.executor; font.bold: true }
                        Label { Layout.topMargin: 8; text: "感知方式"; color: win.mutedInk }
                        Label { color: win.ink; text: s.active.sense || "视觉感知" }
                        Label { text: s.trackingReady ? "视觉跟踪就绪" : "等待 视觉跟踪"; color: win.mutedInk }
                        Item { Layout.fillHeight: true }
                        Label { text: s.phase === "运行中" ? steps[s.step] : "本次已放料"; color: win.mutedInk }
                        RowLayout {
                            spacing: 6
                            Label { color: win.ink; text: s.total; font.pixelSize: 38; font.bold: true }
                            Label { color: win.mutedInk; text: "件"; Layout.alignment: Qt.AlignBaseline }
                        }
                    }
                }
            }
            Rectangle {
                Layout.fillWidth: true; implicitHeight: win.touchHeight + 20
                radius: 12; color: win.panel
                RowLayout {
                    anchors.fill: parent; anchors.margins: 10; spacing: 10
                    ConsoleAction { text: "分选目标"; enabled: s.phase === "就绪"; onClicked: picker.open() }
                    Label { color: win.ink; Layout.fillWidth: true; elide: Text.ElideRight; maximumLineCount: 2; wrapMode: Text.Wrap; text: (["运行中","停止中"].includes(s.phase) ? "本轮目标（已锁定）：" : "") + summary(s.target.items, s.target.materials) }
                    ConsoleAction { primary: true; text: "开始"; enabled: s.initialized && s.trackingReady && !s.visionOnly && s.phase === "就绪" && s.target.items.length > 0; onClicked: station.start() }
                    ConsoleAction { stopAction: true; text: "停止"; enabled: s.phase === "运行中"; onClicked: station.stop() }
                }
            }
        }
        ColumnLayout {
            visible: s.auth; Layout.fillWidth: true; Layout.fillHeight: true; spacing: win.height < 620 ? 5 : 12
            RowLayout {
                Label { text: "工作站设置"; font.pixelSize: 24; font.bold: true; Layout.fillWidth: true }
                Label { text: "生效版本  " + s.active.revision + "  ·  " + s.active.name }
            }
            ScrollView {
                id: settingsScroll
                Layout.fillWidth: true; Layout.fillHeight: true
                contentWidth: availableWidth; clip: true
                ColumnLayout {
                    width: settingsScroll.availableWidth; spacing: 12
                    GridLayout {
                        columns: win.width >= 960 ? 4 : 2; columnSpacing: 16; rowSpacing: 8
                        Label { visible: s.debugSettings; text: "模拟场景" }
                        ComboBox { id: scenario; visible: s.debugSettings; implicitWidth: 218; implicitHeight: win.touchHeight; model: ["正常","相机离线","控制柜离线","缺少标定"]; onActivated: win.edited = true }
                        Label { text: "感知方式" }
                        ComboBox { id: sense; implicitWidth: 218; implicitHeight: win.touchHeight; model: ["视觉感知","视觉感知＋光谱感知"]; onActivated: win.edited = true }
                        Label { text: "执行方式" }
                        ComboBox { id: sorter; implicitWidth: 218; implicitHeight: win.touchHeight; model: ["单机械臂","双机械臂","高速喷阀"]; onActivated: win.edited = true }
                    }
                    Button {
                        text: "确认定义并初始化"; implicitHeight: win.touchHeight
                        onClicked: {
                            if (!win.persistDraft()) return
                            win.edited = false
                            saved.text = s.debugSettings && !s.visionOnly ? station.inspectDraft() : station.inspectHardware()
                            win.loadTracking()
                        }
                    }
                    Label { id: saved; visible: text.length > 0; Layout.fillWidth: true; wrapMode: Text.Wrap }
                    Label { visible: s.confirmed && !s.debugSettings; text: s.diagnostic || ""; Layout.fillWidth: true; wrapMode: Text.Wrap }
                    ColumnLayout {
                        visible: s.initialized && !win.edited; Layout.fillWidth: true; spacing: 10
                        Rectangle { Layout.fillWidth: true; height: 1; color: "#ccd1cd" }
                        Label { text: "视觉感知"; font.bold: true; font.pixelSize: 18 }
                        GridLayout {
                            columns: win.width >= 960 ? 4 : 2; columnSpacing: 16
                            Label { text: "识别模型" }
                            ComboBox { model: s.modelOptions || []; currentIndex: s.modelIndex || 0; implicitWidth: 250; implicitHeight: win.touchHeight; onActivated: index => station.selectModel(index) }
                            Label { text: "跨帧关联阈值（%）" }
                            SpinBox { id: overlap; from: 1; to: 100; editable: true }
                            Label { text: "丢失帧数" }
                            SpinBox { id: missing; from: 1; to: 1000; editable: true }
                            Label { text: "更新帧数" }
                            SpinBox { id: updates; from: 1; to: 1000; editable: true }
                        }
                        RowLayout {
                            Action { text: "应用跟踪参数"; onClicked: saved.text = station.saveTracking(overlap.value / 100, missing.value, updates.value) ? "参数已保存，等待新的跟踪帧" : "参数未保存" }
                            Label { text: s.trackingReady ? "跟踪就绪" : "等待跟踪帧" }
                        }
                        Label { visible: s.hasNir; text: "光谱感知 · 融合待联调" }
                        Label { text: win.executor + " · 真机执行待联调" }
                    }
                }
            }
        }
    }
    Dialog {
        id: discard
        width: 340
        title: "放弃工位定义的修改？"
        anchors.centerIn: parent; modal: true; padding: 18
        contentItem: RowLayout {
            Action { text: "继续编辑"; onClicked: discard.close() }
            Action { text: "放弃修改"; onClicked: { discard.close(); station.lock() } }
        }
    }
    Dialog {
        id: picker
        padding: 16
        background: Rectangle { radius: 14; color: "#fafbf9"; border.color: "#cbd1cb" }
        title: "分选目标"
        width: Math.min(win.width - 32, 740); anchors.centerIn: parent; modal: true
        property var items: []
        property var materials: []
        property bool anyMaterial: false
        onAboutToShow: {
            items = s.target.items.slice(); materials = s.target.materials.slice()
            anyMaterial = !materials.length
        }
        function toggle(list, value) {
            return list.includes(value) ? list.filter(v => v !== value) : list.concat([value])
        }
        contentItem: ColumnLayout {
            spacing: 7
            Label { text: "物料   ·   已选 " + picker.items.length + " 项   ·   灰色表示当前模型不支持"; font.bold: true }
            GridLayout {
                columns: 5; Layout.fillWidth: true
                Repeater { model: s.items
                    Action { required property string modelData; required property int index
                        Layout.fillWidth: true; implicitWidth: 90
                        enabled: (s.supportedItems || []).includes(modelData)
                        primary: enabled && picker.items.includes(modelData)
                        implicitHeight: 62
                        contentItem: RowLayout {
                            spacing: 5
                            MaterialIcon { material: modelData; ink: primary ? "white" : "#37443b"; Layout.preferredWidth: 32; Layout.preferredHeight: 32 }
                            Text { Layout.fillWidth: true; text: modelData; color: primary ? "white" : "#202320"; font.pixelSize: 13; wrapMode: Text.WrapAnywhere }
                            Text { visible: primary; text: "✓"; color: "white" }
                        }
                        Accessible.name: modelData
                        onClicked: {
                            picker.items = picker.toggle(picker.items, modelData)
                        }
                    }
                }
            }
            Label { visible: s.hasNir; text: "材质（可多选）"; font.bold: true }
            RowLayout {
                visible: s.hasNir; Layout.fillWidth: true
                Repeater { model: ["不限材质"].concat(s.materials)
                    Action { required property string modelData; required property int index
                        Layout.fillWidth: true; implicitWidth: 75; implicitHeight: win.touchHeight
                        primary: index === 0 ? picker.anyMaterial : picker.materials.includes(modelData)
                        text: (primary ? "✓ " : "") + modelData
                        onClicked: {
                            picker.anyMaterial = index === 0
                            picker.materials = index === 0 ? [] : picker.toggle(picker.materials, modelData)
                        }
                    }
                }
            }
            Label { Layout.fillWidth: true; wrapMode: Text.Wrap
                text: applyGoal.enabled ? summary(picker.items, picker.materials) : (!picker.items.length ? "请至少选择一种物料" : "请选择材质或点选“不限材质”") }
            RowLayout {
                Item { Layout.fillWidth: true }
                Action { text: "取消"; onClicked: picker.close() }
                Action { id: applyGoal; text: "应用目标"; primary: true
                    enabled: picker.items.length > 0 && (!s.hasNir || picker.anyMaterial || picker.materials.length > 0)
                    onClicked: if (station.applyTarget(picker.items, picker.materials)) picker.close()
                }
            }
        }
    }
    Dialog {
        id: login
        objectName: "pinDialog"
        anchors.centerIn: parent; width: 360; modal: true
        property string digits: ""
        property string first: ""
        property string errorText: ""
        title: s.legacy ? "验证原设置密码" : s.enrolled ? "设置密码" : "创建六位数字密码"
        function pressDigit(value) {
            if (value === "清空") { digits = ""; return }
            if (value === "退格") { digits = digits.slice(0,-1); return }
            errorText = ""
            digits += value
            if (digits.length < 6) return
            let code = digits
            digits = ""
            if (!s.enrolled && !first) { first = code; return }
            if (!s.enrolled && first !== code) { first = ""; errorText = "两次密码不一致，请重设"; return }
            if (station.unlock(code)) {
                win.loadSettings(); login.close()
            } else errorText = s.message
        }
        contentItem: ColumnLayout {
            spacing: 8
            TextField { id: old; visible: s.legacy; Layout.fillWidth: true; placeholderText: "原设置密码"; echoMode: TextInput.Password }
            Action { visible: s.legacy; text: "验证"; onClicked: { station.unlock(old.text); old.clear(); login.errorText = s.message } }
            Label { visible: !s.legacy; text: login.errorText || (login.first ? "再次点击六位数字确认" : "点击六位数字密码") }
            Label { visible: s.legacy; text: login.errorText }
            Label { visible: !s.legacy; Layout.alignment: Qt.AlignHCenter; text: "● ".repeat(login.digits.length) + "○ ".repeat(6-login.digits.length); font.pixelSize: 22 }
            GridLayout {
                visible: !s.legacy; Layout.fillWidth: true; columns: 3; rowSpacing: 6; columnSpacing: 6
                Repeater { model: ["1","2","3","4","5","6","7","8","9","清空","0","退格"]
                    Action { required property string modelData; text: modelData; implicitWidth: 72; Layout.fillWidth: true; onClicked: login.pressDigit(modelData) }
                }
            }
            Action { text: "取消"; Layout.fillWidth: true; onClicked: login.close() }
        }
        onClosed: { digits = ""; first = ""; errorText = ""; old.clear(); if (!s.auth) station.lock() }
    }
}
