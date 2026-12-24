//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick
import QtQuick.Shapes
import QtQuick.Controls.Basic

// The native pointer handlers keep the grab. All radii are in item coordinates.
Item {
    id: root
    required property var tool
    readonly property bool erase: !!tool && tool.mode === "erase" && !tool.sizing
    clip: true

    component Ring: Shape {
        id: ring
        required property real r
        property bool featherGuide: false
        preferredRendererType: Shape.CurveRenderer
        antialiasing: true
        x: root.tool ? root.tool.center.x - r : 0
        y: root.tool ? root.tool.center.y - r : 0
        width: 2 * r
        height: width
        visible: r > 0
        ShapePath {
            strokeColor: appTheme.maskOverlayControlOutlineColor
            strokeWidth: appTheme.maskOverlayGuideOuterWidth
            fillColor: "transparent"
            strokeStyle: ring.featherGuide || root.erase ? ShapePath.DashLine : ShapePath.SolidLine
            capStyle: ShapePath.RoundCap
            dashPattern: [4 / strokeWidth, 6 / strokeWidth]
            PathAngleArc {
                centerX: ring.r
                centerY: ring.r
                radiusX: ring.r
                radiusY: ring.r
                sweepAngle: 360
            }
        }
        ShapePath {
            strokeColor: appTheme.maskOverlayControlColor
            strokeWidth: appTheme.maskOverlayGuideInnerWidth
            fillColor: "transparent"
            strokeStyle: ring.featherGuide || root.erase ? ShapePath.DashLine : ShapePath.SolidLine
            capStyle: ShapePath.RoundCap
            dashPattern: [4 / strokeWidth, 6 / strokeWidth]
            PathAngleArc {
                centerX: ring.r
                centerY: ring.r
                radiusX: ring.r
                radiusY: ring.r
                sweepAngle: 360
            }
        }
    }
    Ring {
        featherGuide: true
        r: root.tool && root.tool.feather > 0 ? root.tool.outerRadius : 0
    }
    Ring { r: root.tool ? root.tool.radius : 0 }
    // The linear falloff reaches half strength midway between the core and the tip.
    Ring {
        objectName: "brushHalfStrengthGuide"
        featherGuide: true
        r: root.tool && root.tool.hardness < 100
           ? root.tool.radius * (1 + root.tool.hardness / 100) / 2 : 0
    }
    Text {
        visible: root.erase || !!root.tool && root.tool.sizing
        x: (root.tool ? root.tool.center.x : 0) - width / 2
        y: (root.tool ? root.tool.center.y : 0) - height / 2
        text: root.erase ? "−" : "↔"
        font.family: appTheme.uiFontFamily
        font.pixelSize: appTheme.fontSizeHeadline
        color: appTheme.maskOverlayControlColor
        style: Text.Outline
        styleColor: appTheme.maskOverlayControlOutlineColor
    }
    Label {
        visible: !!root.tool && root.tool.sizing
        x: root.tool ? Math.max(0, Math.min(root.width - width, root.tool.center.x - width / 2)) : 0
        y: {
            if (!root.tool) return 0
            const gap = root.tool.outerRadius + appTheme.spaceSm
            const bottom = root.tool.center.y + gap
            return bottom + height <= root.height ? bottom
                   : Math.max(0, root.tool.center.y - gap - height)
        }
        text: root.tool ? qsTr("%1 px").arg(root.tool.diameter) : ""
        color: appTheme.textColor
        font.family: appTheme.headlineFontFamily
        font.pixelSize: appTheme.fontSizeBody
        font.weight: appTheme.fontWeightStrong
        padding: appTheme.spaceXs
        background: Rectangle {
            color: appTheme.bgPanelColor
            radius: appTheme.controlRadiusSmall
            border.color: appTheme.controlBorderColor
        }
    }
}
