# AltRaw QML design guide

Use the [visual identity guide](../../../../docs/VI/README.md) for the mark, palette,
type specimens and composition. This guide explains how to apply them in Qt Quick.

Start with a [shared control](qml). For custom drawing, bind to the named `appTheme`
property for the role. [AppTheme properties](../../include/ui/alcedo_main/app_theme.hpp)
and their [values](app_theme.cpp) define the runtime theme. Keep Qt Quick Controls on
**Basic**. Do not import Material or build a second palette in feature QML.

## Layout and surfaces

Give the photograph or grid the flexible area. Keep related tools together and align
their headings, labels and controls. Make the content scroll before it displaces an
essential action. At narrow widths, wrap labels and move related controls together to
the next line. Keep the focus order consistent with the reading order.

| Role | Use |
| --- | --- |
| Window surround | `bgCanvasColor` |
| Peer panels, rails, filmstrip and empty viewport | `cardSurfaceColor` with `panelRadius` |
| Input, list or navigation track | `bgBaseColor` with `controlRadiusSmall` |
| Raised field or secondary action | `controlFillColor`, `controlBorderColor`, `controlRadius` |
| Floating surface | `bgDeepColor` |
| Edge or separator | A 1 px `cardBorderColor` edge or `dividerColor` rule where spacing alone is unclear |

Use logical pixels. Choose spacing by relationship. Use `spaceXs` (4) for an inset,
`spaceSm` (8) between related controls, `spaceMd` (12) for panel padding and
`spaceLg` (16) or `spaceXl` (20) between groups. Keep a title and its content on
one surface. Use `CollapsibleSection` for folding groups and `AlcedoScrollBar` for
scrolling regions. Keep the scroll bar clear of values and pointer handlers.

## Typography

Use `uiFontFamily` for labels, file names, paths and instructions. Inter remains the
primary family in both languages. The registered substitution supplies Chinese glyphs.
Use the theme's size, line height and weight together.

| Role | Size | Line height | Weight |
| --- | --- | --- | --- |
| Caption | `fontSizeCaption` | `lineHeightCaption` | `fontWeightRegular` |
| Label or value | `fontSizeBody` | `lineHeightBody` | `fontWeightRegular` or `fontWeightStrong` |
| Subheading | `fontSizeTitle` | `lineHeightTitle` | `fontWeightStrong` |
| Panel heading | `fontSizeSection` | `lineHeightSection` | `fontWeightHeading` |
| Headline | `fontSizeHeadline` | `lineHeightHeadline` | `fontWeightHeading` with `headlineFontFamily` |

Reserve `fontSizeMicro` for dense data such as plot ticks. For a wordmark, use
`headlineFontFamily` and `fontWeightHeading` with no gap between the accent and
`textColor` parts. Expose one accessible name, AltRaw.

### Data text

Use `headlineFontFamily` with `font.features: { "tnum": 1 }` for counts, sizes and
progress readouts. Use [DataFormat](qml/DataFormat.js) for localized grouping and
short counts. Reserve `monoFontFamily` for history identifiers, before and after
deltas and raw diagnostic text.

Let translated text wrap and bind the parent height to the content's `implicitHeight`.
Elide only in a fixed slot such as a thumbnail caption, uniform tree row or axis label.
Keep the full value available to the user.

## Showing state

Change the layout or icon at the point of action. Keep the result visible after the
pointer leaves. Use text for a value, an unfamiliar choice, an error or a way to
recover. Expose the translated accessible name, role and state even when the icon
alone is enough on screen.

Separate names, counts and states into aligned fields. Do not join them with a
centered dot or other punctuation. Use plain labels and icons. A new pill, badge,
chip, tag or status dot requires an explicit request for that use.

### Monochrome selection and restrained theme blue

Choose the treatment by what the user is selecting. Use the same rule in Classic.
Never use an accent frame, tint, stripe, glow or solid accent fill for selection.

| Target | Persistent indication |
| --- | --- |
| Compact choice or dense list row | Inset `editorListSelectedFillColor` with `editorListSelectedInkColor` for all text and symbols. Invert secondary actions too. |
| Segmented navigation | One light thumb on a recessed track. Use `SegmentedCardSwitcher` or `SlidingIconNav`. Keep the individual segments transparent. |
| Collection in a tree | Quiet `controlHoveredFillColor` well and stronger name. Keep the hierarchy visible. |
| Photo | One neutral outline following the image or tile. In the filmstrip, use `textColor` for the open photo and `textMutedColor` for other selected photos. |
| Node, group or mask | Keep the fill and icon colors. Use a 1 px `textColor` outline, or `graphSelectionOutlineColor` in the graph. Give the selected child the strongest edge and emphasize its parent through the heading. |
| Independent toggle | Change the glyph or its fill. In a layer strip switch the glyph from `textMutedColor` to `textColor` without a new background. |

**Hover and press** are temporary. Use the control's neutral feedback and keep the
selection readable. **Keyboard focus** must be visible independently of selection.
Use the shared focus treatment. The accent focus ring on an icon action belongs
only to the focused control. **Disabled** controls set `enabled: false` and mute their
contents. Keep the surrounding panel at its normal contrast.

## Actions and input

Use **IconActionButton** for structural actions. The hit area, visible well, glyph
and source request have different sizes. Choose the complete normal or compact set.

| Mode | Hit area | Well | Glyph | Source |
| --- | ---: | ---: | ---: | ---: |
| Normal | 44 | 36 | 22 | 24 |
| Compact rail or navigation | 40 | 32 | 18 | 20 |

Use the `iconButtonHitSize`, `iconOpticalSize` and `iconSourceSize` properties or their
`Compact` variants. Use `ColorImage` with `iconColor` or the appropriate selected ink.
Give icon actions a translated tooltip, shortcut where available, `Accessible.name`
and keyboard activation. Keep adjacent hit areas separate.

Reuse an approved symbol for its existing meaning. Before adding, replacing or
assigning an SVG to a new meaning, explain the use and source and obtain the user's
asset or explicit approval. Prefer [Tabler](https://tabler.io/icons) for structural
icons. Keep the source name, URL and license in each new SVG. Preserve its geometry.
Do not draw, trace or generate icon paths. The standard outline uses a 24 × 24 viewBox,
white stroke and 1.5 stroke width. Preserve approved filled artwork and special weights.

### Neutral actions

Use `DialogActionButton` with `light` for the primary action on a neutral surface and
`normal` for secondary actions. Reserve `accent` for a deliberate primary emphasis.
It pairs `accentColor` with `bgCanvasColor` ink. Let the button handle theme changes,
hover and press. Keep Library controls neutral apart from the wordmark and import ring.

Use `ThemeSwitch` for an immediate on/off setting and `ThemeCheckBox` for inclusion
in a set. Use `AlcedoSlider` for numeric sliders and `AdjustmentSlider` for model-backed
adjustments. Keep units, the default position and any extended range clear.

### Context menus

Use `AppContextMenu`, `AppMenuItem` and `AppMenuSeparator`. Keep a common leading
column for check marks. Use an inset neutral highlight for hover and keyboard focus.
Keep fixed commands accessible when a long list of destinations scrolls.

## Working over photographs

Keep the image's proportions. Draw selection outside the image and keep guides
readable on light and dark detail. Keep RGB channels, sample colors, color labels and
mask coverage independent of the theme accent. Use the scope colors for plot data
and neutral strokes for the grid.

### Editor viewport Mask overlay

Use a light and dark stroke together for editing guides. Keep handle and line sizes
constant in logical pixels as the view zooms. A brush footprint follows the image
scale. Show editing guides only for the active tool or mask.

The viewport composites coverage once, using `maskCoverageTintColor` and
`maskCoverageTintOpacity`. Keep controls above that layer. The tint is display-only
and takes no input. Keep it out of thumbnails, scopes and exports.

## Feedback and motion

- **Empty.** Keep the layout stable. Offer the next action when it is unclear. Distinguish
  an empty collection from a filter that found no matches.
- **Working.** Keep useful content visible. Use `SkeletonBlock` for missing content,
  `StaggeredGridMark` for compact activity and `ThemedProgressBar` for progress.
  Never show an empty result while the first load is in progress.
- **Error.** Put `AlertBadge` beside the affected control. Use `dangerColor` for the
  warning symbol and `textColor` for the explanation. Offer an available recovery
  action and selectable, copyable details. Use `ViewportRenderAlert` when a render
  failure prevents the user from working with the open photograph.

Use `motionFoldOpenMs`, `motionFoldCloseMs`, `motionFadeMs` and `motionEasing` for
disclosure and fades. Keep input responsive. Stop repeating animation when work
ends or the indicator leaves view. With `reduceMotion`, go directly to the final
state and keep a static indication of work.

## Review and maintenance

Check both themes, English and Simplified Chinese, narrow layouts and display scales
of 1×, 1.5× and 2×. Move the pointer away, navigate by keyboard and check the accessible
state. Inspect relevant combinations of selection, focus, disabled controls, loading,
failure and reduced motion. Check overlays against both light and dark photographs.

Add a missing shared value to AppTheme. Update this guide when the way to choose a
control or apply a role changes. Update the visual identity guide when the identity
itself changes. Keep feature behavior in its specification, verification in the
relevant plan or pull request, and asset provenance in the asset. Applying an
existing rule needs no new entry in either guide.
