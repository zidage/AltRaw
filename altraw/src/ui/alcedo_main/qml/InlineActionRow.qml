//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick
import QtQuick.Layouts

// Keep the trailing actions together until even a line of their own is too narrow.
Item {
    id: root

    property alias leading: leadingSlot.data
    property alias actions: group.data
    readonly property bool stacked: leadingSlot.width > 0 && width < implicitWidth

    Layout.fillWidth: true
    Layout.minimumWidth: 0
    implicitWidth: leadingSlot.width + (leadingSlot.width > 0 ? appTheme.spaceSm : 0)
                   + group.naturalWidth
    implicitHeight: stacked ? leadingSlot.height + appTheme.spaceXs + group.height
                            : Math.max(leadingSlot.height, group.height)

    Row {
        id: leadingSlot
        y: root.stacked ? 0 : Math.round((root.height - height) / 2)
    }

    GridLayout {
        id: group

        readonly property real naturalWidth: {
            let total = 0
            for (const action of children) {
                if (action.visible)
                    total += (total > 0 ? columnSpacing : 0) + action.implicitWidth
            }
            return total
        }

        anchors.right: parent.right
        y: root.stacked ? leadingSlot.height + appTheme.spaceXs
                        : Math.round((root.height - height) / 2)
        columnSpacing: appTheme.spaceXs
        rowSpacing: appTheme.spaceXs
        columns: root.width >= naturalWidth ? 2 : 1
    }
}
