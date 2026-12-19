# HudEditorLink (for plugin authors)

One file, `HudEditorLink.cs`, MIT. Copy it into your plugin to work with the HUD Layout Editor 1.4.0 or later.
It talks to the editor only through AppDomain data, so your plugin loads and works the same when the editor
isn't installed.

What your windows get:
- A box in the editor that the player can move, resize, hide and lock. `Place(stockPos, stockSize)` returns
  where to draw your window this frame.
- `Locked`: true while the player has locked the window. Turn off your own dragging while it is.
- `HidesGamePart(id, label)` / `ShowGamePart(id)`: if your plugin hides part of the game (chat, a prompt,
  a menu you replace), announce it, and check `ShowGamePart` before you hide it. The player can then show
  the game's own part again from the editor's "Show hidden game parts and menus" list.

The keys it uses, if you'd rather write them yourself (`<key>` is `<InternalName>/<window name>`):

| Key | Who writes it | Value |
| --- | --- | --- |
| `HudEditor.SelfPlaced:<key>` | your plugin | `float[4]` x, y, width, height where you'd draw it |
| `HudEditor.Move:<key>` | editor | `float[4]` offset x, offset y, scale, hidden (1 or 0) |
| `HudEditor.Locked:<key>` | editor | `true` while locked |
| `HudEditor.Vanilla:<plugin>` | your plugin | `string[]` of `<plugin>/<id>` you hide |
| `HudEditor.Vanilla:<plugin>/<id>` | your plugin | label shown in the editor |
| `HudEditor.ShowVanilla:<plugin>/<id>` | editor | `true` when the player wants the game's part back |

Server rules still apply: only move and hide what the player already sees.
