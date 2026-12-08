import QtQuick
import QtQuick.Shapes

Item {
    id: icon
    required property string material
    property color ink: "#27312b"
    // All outlines use a 32-unit drawing space.
    readonly property var outlines: ({
        "塑料瓶": "M13 2h6v4h-6z M14 6v3c0 3-5 4-5 8v10q0 3 3 3h8q3 0 3-3V17c0-4-5-5-5-8V6 M10 17h12 M10 23h12",
        "塑料管": "M4 22v-7a7 7 0 017-7h12v7H12q-1 0-1 2v5z M3 22h9v4H3z M23 6h5v11h-5z",
        "塑料盖/盒": "M3 11l12-6 14 5-12 7z M4 13v10l13 5 11-7v-9 M17 17v11",
        "塑料袋/膜": "M7 11V4h4v6q5 4 10 0V4h4v8l2 16q-11 3-22 0z M9 16l2 7 M22 17l-2 7",
        "纸皮": "M3 13l17-8 10 6-17 8z M3 17l10 6 17-8 M3 21l10 6 17-8",
        "木板": "M3 18L22 5l7 8L10 27z M9 19l7-5 M16 18l7-5 M10 22l2-1",
        "利乐包": "M9 3h13v4l4 5v16H7V12l4-5z M11 7h11 M7 12h19 M20 12v16 M12 19l3-2 2 3-3 3z",
        "易拉罐": "M8 6a8 3 0 1016 0 8 3 0 10-16 0z M8 7l1 5v13c0 4 14 4 14 0V12l1-5 M10 23q6 3 12 0 M14 6h4",
        "泡沫": "M3 13l5-5 4 1 4-4 4 2 4-1 5 5-2 12-14 5-9-6z M4 14l9 5 15-6 M13 19v8 M8 17v1 M18 21v1 M22 17v1",
        "布条": "M4 8q7-5 13 2t11-1l-2 9q-6 6-13-1t-11 0z M4 18l-1 4 M7 17l-1 5 M10 17l-1 4",
        "气泡袋": "M6 4h20v24H6z M7 9h18 M10 14a2 2 0 104 0 2 2 0 10-4 0 M18 14a2 2 0 104 0 2 2 0 10-4 0 M14 21a2 2 0 104 0 2 2 0 10-4 0",
        "纸塑袋": "M8 4l16 1-1 4 3 17-5 3-15-2 3-18z M9 9h14 M9 22l11 2 3-2 M20 24l1 5",
        "编织袋": "M9 4h14l-2 5q7 9 6 17-11 5-22 0-1-8 6-17z M10 9h12 M9 16l10 10 M14 14l10 10 M9 23l9-9 M15 26l9-9",
        "网格布": "M4 6l22-2 2 22-22 2z M11 6l2 21 M18 5l2 21 M5 13l21-2 M6 20l21-2",
        "隔音棉": "M3 17l4-7 4 4 4-8 4 5 4-7 6 10-4 9-17 5z M3 17l6 5 17-6 M9 22l-1 6"
    })
    Item {
        anchors.centerIn: parent
        width: 32; height: 32
        scale: Math.min(icon.width, icon.height) / 32
        Shape {
            anchors.fill: parent
            preferredRendererType: Shape.CurveRenderer
            ShapePath {
                strokeColor: icon.ink; fillColor: "transparent"
                strokeWidth: 1.5; capStyle: ShapePath.RoundCap; joinStyle: ShapePath.RoundJoin
                PathSvg { path: icon.outlines[icon.material] || "" }
            }
        }
    }
}
