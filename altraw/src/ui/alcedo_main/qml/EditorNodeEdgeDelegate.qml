//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick
import QtQuick.Shapes
import QuickQanava 2.0 as Qan

Qan.EdgeItem {
    id: wire
    objectName: "editorNodeEdge"
    property bool candidate: false
    property bool emphasized: false
    property color color: appTheme.graphCandidateEdgeColor
    readonly property color ink: emphasized ? appTheme.textColor
                                          : candidate ? appTheme.graphCandidateEdgeColor : appTheme.graphEdgeColor
    Qan.EdgeStyle {
        id: wireStyle
        lineWidth: appTheme.graphEdgeWidth
        lineColor: wire.ink
        lineType: Qan.EdgeStyle.Curved
        srcShape: Qan.EdgeStyle.None
        dstShape: Qan.EdgeStyle.None
    }
    Component.onCompleted: {
        style = wireStyle
        srcShape = Qan.EdgeStyle.None
        dstShape = Qan.EdgeStyle.None
    }

    // Each cubic adds two controls and one endpoint. The adapter picks this
    // same path in scene coordinates, including the two bends of a return.
    readonly property list<point> curve: {
        const a = p1
        const b = p2
        const dy = b.y - a.y
        const t = Math.max(14, dy * 0.55)
        if (dy > 0)
            return [a, Qt.point(a.x, a.y + t), Qt.point(b.x, b.y - t), b]
        const start = sourceItem?.parent?.hostNodeItem
        const end = destinationItem?.parent?.hostNodeItem
        const left = Math.min(start ? start.x - x : a.x, end ? end.x - x : b.x) - appTheme.graphPortHitSize
        const right = Math.max(start ? start.x + start.width - x : a.x,
                               end ? end.x + end.width - x : b.x) + appTheme.graphPortHitSize
        const side = a.x + b.x <= left + right ? left : right
        const mid = (a.y + b.y) / 2
        return [a, Qt.point(a.x, a.y + t), Qt.point(side, a.y + t), Qt.point(side, mid),
                Qt.point(side, b.y - t), Qt.point(b.x, b.y - t), b]
    }

    Shape {
        anchors.fill: parent
        visible: !wire.hidden
        preferredRendererType: Shape.CurveRenderer
        ShapePath {
            strokeColor: wire.ink
            strokeWidth: appTheme.graphEdgeWidth
            fillColor: "transparent"
            capStyle: ShapePath.FlatCap
            startX: wire.p1.x
            startY: wire.p1.y
            PathCubic {
                control1X: wire.curve[1].x
                control1Y: wire.curve[1].y
                control2X: wire.curve[2].x
                control2Y: wire.curve[2].y
                x: wire.curve[3].x
                y: wire.curve[3].y
            }
            PathCubic {
                control1X: (wire.curve[4] ?? wire.p2).x
                control1Y: (wire.curve[4] ?? wire.p2).y
                control2X: (wire.curve[5] ?? wire.p2).x
                control2Y: (wire.curve[5] ?? wire.p2).y
                x: wire.p2.x
                y: wire.p2.y
            }
        }
    }
}
