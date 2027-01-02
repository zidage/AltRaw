# AltRaw visual identity

![AltRaw app icon and wordmark on a light background](../header.png)

AltRaw is a RAW editor and photo library. The app icon carries a full spectrum of color.
Inside the editor, the photograph takes that role. Dark neutral panels and light controls
give a photographer a steady surround for judging a small change in exposure or white balance.

## Name and mark

Write **AltRaw** as one word, with a capital A and R. Keep that spelling in all languages.
In running text, use the surrounding typeface and color.

The **wordmark** uses Manrope Bold. Set both parts on one baseline with no space between
them. On the light project header, use BlueBar blue for **Alt** and black for **Raw**.
In the app, use the theme accent for **Alt** and the primary text color for **Raw**.
Keep the mark on a plain surface, clear of nearby controls and image detail.

![Porcelain app icon at large and small sizes, standard on the left and classic macOS on the right](../../altraw/src/config/ICON/AltRaw-Porcelain/Preview.png)

The **Porcelain app icon** has three filters in red, blue and green order from top to
bottom. The long blue filter forms the crossbar of the A. A narrow gap separates it from
the folded steel edge. Preserve that gap, the spectrum at upper right and the porcelain
background. Keep the full square canvas and its proportions.

| Use | Artwork |
| --- | --- |
| Application, installer or launcher | Use the [platform artwork](../../altraw/src/config/ICON/AltRaw-Porcelain/README.md) with its supplied margins and shadows. |
| Small icon | Choose the [matching PNG](../../altraw/src/config/ICON/AltRaw-Porcelain/PNG). The 16–32 px versions have specially spaced filters. |
| Large illustration | Start with the [sRGB master](../../altraw/src/config/ICON/AltRaw-Porcelain/PNG/AltRaw-2048.png). |
| Flat reproduction | Use the supplied [color](../../altraw/src/config/ICON/AltRaw-Porcelain/Source/AltRaw-Color.svg) or [monochrome](../../altraw/src/config/ICON/AltRaw-Porcelain/Source/AltRaw.svg) drawing. |

## Color

![Default and Classic wordmarks with accent, canvas, panel, well, text and selection swatches](color.png)

**Brand.** BlueBar blue `#357DED` identifies AltRaw. Classic uses gold `#FCC704` inside
the application. A change of theme leaves the app icon and published artwork intact.

**Surfaces.** Keep the canvas darkest. Use the same panel tone on both sides of the
photograph. Separate inputs and tracks from their panel with a small change in lightness.
The panel and well reverse their brightness order in Classic.

**Selection.** Use a light neutral fill with dark lettering for a compact choice. On a
photograph or a node, trace the outside edge in a neutral tone so the contents stay
unchanged. When a mask is selected, emphasize its row and keep the parent group quiet.
A blue or gold frame would introduce color beside the very pixels the user is judging.

**Image data.** A red channel, a sample of skin and a color label each carry information.
Keep their colors independent of the theme. Use the accent sparingly for a primary action.
Keep an error identifiable by its symbol and explanation in either theme.

## Typography

![Manrope headline and count, Inter and Noto Sans SC labels, and DM Mono history data](type.png)

- **Manrope** gives the wordmark, headlines and prominent figures their shape. Use tabular
  figures for changing counts so the digits stay aligned.
- **Inter** carries labels, instructions and file names. **Noto Sans SC** supplies Chinese
  glyphs alongside the Latin letters. Keep the same alignment and hierarchy in both languages.
- **DM Mono** distinguishes identifiers, edit deltas and raw diagnostic text. Use the regular
  interface face for the surrounding explanation.

Group a name and its value by position. For a column of exposures, align the labels on the
left and the values on the right. Let the sign, decimal places and unit travel with the number.

## Composition

![A grassland photograph between scopes on the left and adjustment controls on the right](../images/editor.jpg)

*Photograph by zidage. The sky fills most of the frame. The selected tools stand out in
light neutral squares without introducing a second blue.*

In the Library, align the grid so the eye can move easily from frame to frame. In the
Editor, give one photograph the largest uninterrupted area. Let the tools fold away
without changing the order of the remaining controls.

Use a **4 px rhythm**. Keep related items close, leave a wider gap between groups and align
controls to the same few edges. A panel contains its title, controls and actions. Use space
and alignment before adding a divider. Reserve a separate surface for a separate task.

## Icons and motion

The app icon is dimensional. Tool icons are simple monochrome shapes with a consistent stroke
and optical weight. Reuse the same symbol for the same action wherever it appears.

Show state at the point of action. A disclosure arrow turns as its section opens. A layer
action brightens in place. A flag changes from outline to gray to white as it applies to
none, some or all of the selected photographs. Each change remains legible at rest.

Motion connects the two positions of a control or reveals the contents of a section. The
final arrangement must explain the result even when motion is turned off.

## Photography

![Two versions of the same aerial photograph aligned along a comparison divider](../images/comparison.jpg)

*Photograph by Ryan Breitkreutz, Signature Edits. Follow a paving line across the divider
to check the alignment of the two views.*

For a comparison, hold crop, scale and position constant so the edit is the visible
difference. For a tool demonstration, choose a photograph that makes the effect easy to
judge. Retain enough of the interface to identify the tool. Place explanations and credits
outside the photograph and preserve the photographer's attribution.

For implementation, see the [QML design guide](../../altraw/src/ui/alcedo_main/DESIGN.md).
