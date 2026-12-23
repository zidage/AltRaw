# AltRaw Porcelain · BlueBar 02

三颗滤片从上到下为红、蓝、绿。蓝色长滤片构成 A 的横杠，右端与蓝钢斜边平行，中间留有空隙。保留滤片的内嵌边缘、右上角的光谱和瓷白底色。Preview.png 左侧为通用图标，右侧为传统 macOS 图标，下方分别列出 64、48、40、32、24、16 像素的版本。

应用默认品牌蓝和 README 头图中 Alt 的颜色均为 `#357DED`，头图中的 Raw 为黑色。头图 `docs/header.png` 使用 PNG/AltRaw-1024.png 和仓库中的 Manrope、Inter Italic 字体，输出尺寸为 2880 × 900。

## 母版与 Qt

- Source/AltRaw-Porcelain.blend 是 Blender 4.3 的 Cycles 场景。Source/AltRaw.svg 为单色矢量版，Source/AltRaw-Color.svg 为平面彩色版。SVG 用渐变近似渲染光谱。
- PNG/AltRaw-2048.png 是 sRGB 渲染母版。16 到 32 像素单独调整了滤片间隔和蓝色横杠的长度。新尺寸请按用途选择，避免从小图放大。
- 本目录的文件由手工制作，没有生成脚本。旧的 scripts/build_app_icons.ps1 用 cargo tauri icon 从一张母版缩放出全部尺寸，会覆盖单独绘制的小尺寸和平台处理，已归档到 altraw/deprecated/ao_app_icon。更换图标时替换本目录中的文件，然后运行 scripts/check_app_icon_assets.py。
- 本目录的 Source、Preview、MSIX 和设计工程不打进应用。

## 接入

| 位置 | 使用的文件 | 引用处 |
| --- | --- | --- |
| Windows EXE 资源（资源管理器） | Windows/AltRaw.ico | altraw/src/config/ICON/alcedo_main.rc，OBJECT_DEPENDS 在 altraw/src/ui/alcedo_main/CMakeLists.txt |
| Windows 和 Linux 的窗口、任务栏、Alt+Tab | PNG/AltRaw-16.png 到 AltRaw-256.png，共 19 档 | altraw/src/config/resource.qrc，altraw/src/ui/alcedo_main/main.cpp |
| 快捷方式图标文件 bin/altraw_bluebar_02.ico | Windows/AltRaw.ico | altraw/src/ui/alcedo_main/CMakeLists.txt 安装，根 CMakeLists.txt 的 NSIS 快捷方式 |
| NSIS 安装器、卸载器，WiX 产品图标 | Windows/AltRaw.ico | 根 CMakeLists.txt 的 CPACK_NSIS_MUI_ICON、CPACK_NSIS_MUI_UNIICON、CPACK_WIX_PRODUCT_ICON |
| macOS 26 及以后的 Finder、Dock、应用切换器 | macOS/26/AltRaw.icon，由 actool 编译为 Contents/Resources/Assets.car | Info.plist 的 CFBundleIconName = AltRaw，altraw/src/ui/alcedo_main/Info.plist.in |
| macOS CFBundleIconFile | macOS/Classic/AltRaw.icns，原样复制为 Contents/Resources/AltRaw.icns | Info.plist 的 CFBundleIconFile = AltRaw.icns |
| DMG 卷图标 | macOS/Classic/AltRaw.icns | 根 CMakeLists.txt 的 CPACK_PACKAGE_ICON |
| Linux AppImage | PNG/AltRaw-16.png 到 AltRaw-512.png，共 8 档 | scripts/package_linux_appimage.sh |

- scripts/verify_windows_exe_icon.ps1 核对应用和 NSIS 安装器的 RT_ICON 与 ICO 逐帧一致。scripts/verify_windows_install_tree.ps1 另核对 bin/altraw_bluebar_02.ico 与 ICO 相同，且安装目录中没有旧图标文件。
- scripts/verify_macos_install_tree.sh 核对 CFBundleIconName、CFBundleIconFile、Classic ICNS 内容、Assets.car 中的分层图标和旧系统平面图，且包内没有旧图标文件。
- scripts/verify_linux_appimage.sh 核对桌面入口、.DirIcon 和 hicolor 中的 8 档 PNG。scripts/package_macos.sh 核对 DMG 卷图标与应用内的 Classic ICNS 相同。
- scripts/check_app_icon_assets.py 在 CI 中核对本目录：ICO 各帧与同尺寸 PNG 像素一致，ICNS 各块与 iconset 逐字节一致，iconset 与 AppIcon.appiconset 相同，icon.json 引用的图层与 Assets 一致。

## Windows

- Windows/AltRaw.ico 包含 18 档，从 16 到 128 为 32 位 DIB 与透明掩码，256 为 PNG。EXE 资源、安装器、卸载器和快捷方式使用同一 ICO。
- 运行中的窗口图标使用 PNG 组，与 ICO 各帧为相同像素。Qt 按系统请求的尺寸选用对应 PNG，不缩放大图。
- Windows/MSIX 是可选的包清单资源，包含目标像素、两类 unplated 以及 100、125、150、200、400 五档比例。清单按基本名引用，例如 Square44x44Logo.png。当前没有 MSIX 包，这些文件不参与构建。
- 本机 System.Drawing.Icon(path, 256, 256) 选中了 128 帧。需要确定的 256 位图时使用 PNG/AltRaw-256.png。
- 资源管理器按文件路径和序号缓存图标。每次换标都要更新根 CMakeLists.txt 中的 ALTRAW_SHORTCUT_ICON，并在 scripts/verify_windows_install_tree.ps1 中把旧文件名列为停用。此次从 altraw_porcelain.ico 改为 altraw_bluebar_02.ico。
- 固定到任务栏时，Windows 会复制开始菜单快捷方式。旧版卸载器会删除它引用的图标文件。因此 NSIS 安装器更新开始菜单和桌面快捷方式时，也会改写当前用户已有的任务栏 AltRaw.lnk，随后运行 ie4uinit.exe -show 并发送 SHChangeNotify(SHCNE_ASSOCCHANGED)。未固定的用户不会新增固定项。

## macOS 15 及更早版本

- macOS/Classic/AltRaw.icns 含 16、32、128、256、512 pt 的 1x 和 2x 图。AltRaw.iconset 和 Assets.xcassets/AppIcon.appiconset 提供相同 10 张源图。传统版本带透明边距和外阴影。
- 在 Mac 上可以用 iconutil -c icns AltRaw.iconset -o AltRaw.icns 重新生成。
- macOS 13 到 15 通过 CFBundleIconName 读取 Assets.car 中 actool 为旧系统生成的平面图，不显示 Classic 渲染图。Classic ICNS 是 CFBundleIconFile，系统不读取 Assets.car 时使用它，它也是 DMG 卷图标。以下为 actool 26.3 的实测结果：
  - .icon 与同名 .appiconset 一起编译时，appiconset 被丢弃，Assets.car 与只编译 .icon 时相同，与输入顺序无关。
  - 把 .icon 放进 .xcassets 时，actool 忽略 .icon，只编译 appiconset。
  - --minimum-deployment-target 26.0 仍然生成旧系统平面图。
  - 因此任何 actool 输入都无法同时为 macOS 26 提供分层图标、为 macOS 15 提供 Classic 图。
- 尚未在 macOS 15 实机上核对 Finder 和 Dock。

## macOS 26 及以后

- macOS/26/AltRaw.icon 是手工生成的 Icon Composer 源包。包含瓷白渐变背景、蓝钢 Fold.svg、光谱 Option.svg、Ruby.svg、Cobalt.svg、Emerald.svg 五个独立前景。使用完整 1024 方形画布，圆角、反光和阴影交给系统。实际效果随系统外观变化。
- 构建在配置时用 xcrun --find actool 查找 Xcode 26 或更高版本的 actool，编译 .icon，只取 Assets.car。actool 另外生成的 AltRaw.icns 只有 16 和 128 pt，不使用。找不到合适的 actool 时，构建给出警告，包内只有 Classic ICNS，verify_macos_install_tree.sh 会拒绝该包。

## BlueBar 02 核对记录（2026-12-23）

- Windows 和 Linux 的应用程序都包含 Qt 窗口图标的 19 档原始 PNG。Ubuntu 22.04 下生成的 AppImage 通过了启动器图标和安装内容检查。
- Windows 上，LoadImageW 成功加载全部 18 档 ICO。应用和 NSIS 安装器的 RT_ICON 均与 ICO 逐帧一致。WiX MSI 中 ARPPRODUCTICON 引用的图标与 ICO 字节一致。
- 在临时目录中执行 NSIS 生成的快捷方式命令，确认开始菜单、桌面和原有任务栏固定项均从 altraw_porcelain.ico 改为 altraw_bluebar_02.ico。没有固定项时，安装器未创建固定项。此项检查未涉及实际桌面和资源管理器缓存。
- 在 macOS 27.0.1 上用 Xcode 26.3 的 actool 编译了 AltRaw.icon。Assets.car 包含浅色、深色、着色三种 IconImageStack 和旧系统平面图。通过 NSWorkspace 检查了系统返回的图标，并检查了 actool 输出的平面 ICNS。两者都保留了右上光谱和红、蓝、绿的顺序。
- 将本次编译的 Assets.car 和 Classic ICNS 装入现有应用的临时副本，重新签名并打包。应用和挂载后的 DMG 均通过 scripts/verify_macos_install_tree.sh，卷图标与 Classic ICNS 字节一致。

## 平台参考

- [Apple Icon Composer](https://developer.apple.com/documentation/xcode/creating-your-app-icon-using-icon-composer)
- [Apple App icons](https://developer.apple.com/design/human-interface-guidelines/app-icons/)
- [Apple Icon Set](https://developer.apple.com/library/archive/documentation/Xcode/Reference/xcode_ref-Asset_Catalog_Format/IconSetType.html)
- [Microsoft Windows app icon construction](https://learn.microsoft.com/en-us/windows/apps/design/style/iconography/app-icon-construction)
