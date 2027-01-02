//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

pragma ComponentBehavior: Bound
import "ExtensionText.js" as ExtensionText
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

QtObject {
    id: utilities
    required property var panel
    property var views: typeof appModules !== "undefined" ? appModules.extensionViews : null
    readonly property var entries: views ? views.catalog["library.utilities/"].map(item => {
        const id = item.id.replace(/^builtin\./, "")
        const builtin = {
            "search": [qsTranslate("CollectionsPanel", "Search"), "search"],
            "background-tasks": [qsTranslate("CollectionsPanel", "Background Tasks"), "clock-play"],
            "maintenance": [qsTranslate("CollectionsPanel", "Project Maintenance"), "database-cog"]
        }[id]
        return { tabId: id, label: builtin ? builtin[0] : ExtensionText.text(item, item.label),
                 iconSource: builtin ? "qrc:/panel_icons/" + builtin[1] + ".svg"
                                    : item.icon_data || "qrc:/panel_icons/plug.svg",
                 reason: item.reason || "", available: !item.reason && (id !== "maintenance"
                         || (!!panel.maintenanceController && panel.maintenanceController.available)) }
    }) : []
    function run(id) {
        if (id === "search") panel.searchRequested()
        else if (id === "background-tasks") panel.backgroundTasksRequested()
        else if (id === "maintenance") panel.projectMaintenanceRequested()
        else views.activate(id)
    }
}
