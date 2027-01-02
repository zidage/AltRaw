//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

function text(entry, key) {
    if (!entry || !key) return ""
    const views = appModules.extensionViews
    return views.text(entry.package || entry.id, key, views.language)
}
