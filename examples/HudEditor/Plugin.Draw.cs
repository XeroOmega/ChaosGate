using System.Numerics;
using ChaosGate;

namespace HudEditor;

public sealed partial class Plugin
{
    private string _presetName = "";

    private static readonly Vector4 Shade = new(0f, 0f, 0f, 0.28f);

    private static Vector4 A(Vector4 c, float a) => new(c.X, c.Y, c.Z, a);

    public void Draw()
    {
        if (_highlight is { } h)
        {
            var (pos, size) = Area();
            var ppu = size / new Vector2(HudLayout.Width, HudLayout.Height);
            var min = pos + new Vector2(h.Left, h.Top) * ppu;
            var max = pos + new Vector2(h.Right, h.Bottom) * ppu;
            ChaosGate.Draw.RectFilled(min, max, A(Colors.Warn, 0.25f), foreground: true);
            ChaosGate.Draw.Rect(min, max, Colors.Warn, 0, 2, foreground: true);
            _highlight = null;
        }
        if (!_editing)
            return;
        DrawBackdrop();
        DrawToolbar();
    }

    private void DrawBackdrop()
    {
        // An invisible window over the whole game: it takes the mouse from the game while editing, and any other window
        // drawn above it (the toolbar, the plugin manager) still works.
        var display = Ui.DisplaySize;
        Ui.SetNextWindowPos(Vector2.Zero, Cond.Always);
        Ui.SetNextWindowSize(display, Cond.Always);
        const WindowFlags flags = WindowFlags.NoDecoration | WindowFlags.NoBackground | WindowFlags.NoSavedSettings
            | WindowFlags.NoMove | WindowFlags.NoBringToFrontOnFocus | WindowFlags.NoFocusOnAppearing | WindowFlags.NoNav
            | WindowFlags.NoScrollWithMouse;
        if (Ui.Begin("##hud-editor-backdrop", flags))
        {
            _backdropHovered = Ui.IsWindowHovered();
            ChaosGate.Draw.RectFilled(Vector2.Zero, display, Shade);
            var (areaPos, areaSize) = Area();
            ChaosGate.Draw.Rect(areaPos, areaPos + areaSize, A(Colors.Dim, 0.6f), 0, 1);
            var mouse = Ui.MousePos;
            var elements = Elements(onlyDrawn: true);
            var hovered = _drag.Kind != DragKind.None ? null : Under(elements, mouse);
            // Biggest first, so small boxes inside big ones stay on top.
            foreach (var e in elements.OrderByDescending(e => e.StockSize.X * e.StockSize.Y * e.Scale * e.Scale))
                DrawBox(e, e.Id == _selected, e == hovered || e.Id == _drag.Id, mouse);
        }
        else
        {
            _backdropHovered = false;
        }
        Ui.End();
    }

    private void DrawBox(Element e, bool selected, bool hot, Vector2 mouse)
    {
        var accent = e.Hidden ? Colors.Bad : e.Locked ? Colors.Dim : e.Piece != null ? Colors.Accent : Colors.Accent2;
        var min = e.Min;
        var max = e.Max;
        ChaosGate.Draw.RectFilled(min, max, A(accent, selected ? 0.22f : hot ? 0.16f : 0.07f), 3);
        ChaosGate.Draw.Rect(min, max, A(accent, selected || hot ? 1f : 0.55f), 3, selected ? 2.5f : 1.5f);
        var label = $"{e.Label}  {e.Scale * 100:0}%{(e.Hidden ? "  (hidden)" : "")}{(e.Locked ? "  (locked)" : "")}";
        var textPos = new Vector2(min.X + 6, Math.Max(min.Y + 4, 2));
        var textSize = Ui.CalcTextSize(label);
        ChaosGate.Draw.RectFilled(textPos - new Vector2(4, 2), textPos + textSize + new Vector2(4, 2), new Vector4(0, 0, 0, 0.65f), 3);
        ChaosGate.Draw.Text(textPos, Colors.Text, label);
        if ((!selected && !hot) || e.Locked)
            return;
        for (var c = 0; c < 4; c++)
        {
            var p = Corner(e, c);
            var near = Vector2.Distance(p, mouse) <= Handle * 1.4f;
            var half = new Vector2(near ? Handle : Handle * 0.75f);
            ChaosGate.Draw.RectFilled(p - half, p + half, near ? Colors.Text : accent, 2);
            ChaosGate.Draw.Rect(p - half, p + half, new Vector4(0, 0, 0, 0.8f), 2, 1);
        }
    }

    private void DrawToolbar()
    {
        var display = Ui.DisplaySize;
        Ui.SetNextWindowPos(new Vector2(display.X / 2 - 230, 16), Cond.FirstUseEver);
        Ui.SetNextWindowBgAlpha(0.92f);
        var open = true;
        if (Ui.Begin("HUD Layout Editor###hud-editor-toolbar", ref open,
                WindowFlags.AlwaysAutoResize | WindowFlags.NoCollapse | WindowFlags.NoFocusOnAppearing))
        {
            _toolbarMin = Ui.WindowPos;
            _toolbarMax = _toolbarMin + Ui.WindowSize;
            Ui.TextColored(Colors.Dim, "Drag a box to move it. Drag a corner, or scroll over it, to resize.");
            Ui.TextColored(Colors.Dim, "Right-click a box to reset it. Hold Shift to stop snapping.");
            Ui.Separator();
            var elements = Elements(onlyDrawn: true);
            var sel = elements.FirstOrDefault(e => e.Id == _selected);
            if (sel != null)
            {
                Ui.Text(sel.Label);
                Ui.SameLine();
                var locked = sel.Locked;
                if (Ui.Checkbox("Lock##sel", ref locked))
                {
                    sel.Locked = locked;
                    Changed();
                }
                if (Ui.IsItemHovered())
                    Ui.SetTooltip("Keep it where it is: it can't be moved, sized or reset here (and a plugin window can't be dragged by itself) until you unlock it.");
                Ui.BeginDisabled(sel.Locked);
                var scale = sel.Scale * 100;
                Ui.SetNextItemWidth(180);
                if (Ui.SliderFloat("Size##sel", ref scale, MinScale * 100, MaxScale * 100, "%.0f%%"))
                {
                    sel.Scale = Math.Clamp(scale / 100, MinScale, MaxScale);
                    Changed();
                }
                Ui.SameLine();
                var hidden = sel.Hidden;
                if (Ui.Checkbox("Hide##sel", ref hidden))
                {
                    PushUndo();
                    sel.Hidden = hidden;
                    Changed();
                }
                if (sel.Piece is { } piece)
                {
                    Ui.SameLine();
                    var click = piece.Clickable;
                    if (Ui.Checkbox("Clickable##sel", ref click))
                    {
                        piece.Clickable = click;
                        Changed();
                    }
                    if (Ui.IsItemHovered())
                        Ui.SetTooltip("Clicks on the moved piece go to it. Leave off for display-only pieces.");
                }
                if (Ui.Button("Reset this"))
                {
                    PushUndo();
                    sel.Offset = Vector2.Zero;
                    sel.Scale = 1;
                    sel.Hidden = false;
                    Changed();
                }
                Ui.EndDisabled();
                Ui.SameLine();
            }
            else
            {
                Ui.TextDisabled("Click a box to select it.");
            }
            Ui.BeginDisabled(_undo.Count == 0);
            if (Ui.Button("Undo"))
                Undo();
            Ui.EndDisabled();
            Ui.SameLine();
            var snap = _config.Snap;
            if (Ui.Checkbox("Snap", ref snap))
            {
                _config.Snap = snap;
                Changed();
            }
            Ui.SameLine();
            if (Ui.Button("Done"))
                open = false;
            StatusLine();
        }
        else
        {
            _toolbarMin = _toolbarMax = Vector2.Zero;
        }
        Ui.End();
        if (!open)
            SetEditing(false);
    }

    private void StatusLine()
    {
        switch (HudLayout.Status)
        {
            case HudLayoutStatus.Off:
                Ui.TextColored(Colors.Warn, "HUD layout is off in overlay.ini ([hudlayout] enabled=0).");
                break;
            case HudLayoutStatus.OtherPlugin:
                Ui.TextColored(Colors.Warn, "Another plugin controls the HUD layout.");
                break;
            case HudLayoutStatus.Starting:
                Ui.TextColored(Colors.Dim, "Waiting for the game to draw its HUD...");
                break;
        }
    }

    public void DrawSettings()
    {
        var editing = _editing;
        if (Ui.Checkbox("Edit layout on screen", ref editing))
            SetEditing(editing);
        Ui.SameLine();
        Ui.TextDisabled(_config.Hotkey ? "(Ctrl+F7)" : "");
        var hotkey = _config.Hotkey;
        if (Ui.Checkbox("Ctrl+F7 switches edit mode", ref hotkey))
        {
            _config.Hotkey = hotkey;
            Changed();
        }
        var loose = _config.ShowLoose;
        if (Ui.Checkbox("Also edit drawing outside plugin windows", ref loose))
        {
            _config.ShowLoose = loose;
            Changed();
        }
        if (Ui.IsItemHovered())
            Ui.SetTooltip("Some plugins draw things outside their windows, such as name plates and markers. These span the screen and move as one box.");
        StatusLine();
        Ui.Spacing();

        if (Ui.CollapsingHeader("Presets", TreeNodeFlags.DefaultOpen))
        {
            Ui.SetNextItemWidth(200);
            Ui.InputTextWithHint("##presetname", "Preset name", ref _presetName, 64);
            Ui.SameLine();
            Ui.BeginDisabled(_presetName.Trim().Length == 0);
            var exists = _config.Presets.Any(p => p.Name.Equals(_presetName.Trim(), StringComparison.OrdinalIgnoreCase));
            if (Ui.Button(exists ? "Overwrite" : "Save current layout"))
            {
                SavePreset(_presetName);
                _presetName = "";
            }
            Ui.EndDisabled();
            if (_config.Presets.Count == 0)
                Ui.TextDisabled("Save the current layout under a name to switch back to it later.");
            foreach (var preset in _config.Presets.ToList())
            {
                Ui.PushId("preset:" + preset.Name);
                if (Ui.SmallButton("Load"))
                    LoadPreset(preset);
                Ui.SameLine();
                if (Ui.SmallButton("Delete"))
                {
                    PushUndo();
                    _config.Presets.Remove(preset);
                    Changed();
                }
                Ui.SameLine();
                var missing = preset.Panels.Select(p => p.Key.Split('/')[0]).Distinct()
                    .Where(n => _enabledKnown && !_enabled.Contains(n)).ToList();
                Ui.Text(preset.Name);
                if (missing.Count > 0)
                {
                    Ui.SameLine();
                    Ui.TextColored(Colors.Dim, "(off now: " + string.Join(", ", missing) + ")");
                }
                if (Ui.IsItemHovered())
                    Ui.SetTooltip("Windows of plugins that are off keep their place and come back when the plugin is on. " +
                                  "Game HUD pieces the preset hides show again while the plugin that replaces them is off.");
                Ui.PopId();
            }
            Ui.Spacing();
        }

        if (Ui.CollapsingHeader("Game HUD", TreeNodeFlags.DefaultOpen))
        {
            var drawn = HudLayout.DrawnGroups;
            for (var i = 0; i < _config.Pieces.Count; i++)
            {
                var p = _config.Pieces[i];
                Ui.PushId("piece" + i);
                var name = p.Name;
                var custom = p.Rect != null;
                Ui.TextColored((drawn & (1u << i)) != 0 ? Colors.Text : Colors.Dim, name);
                if (FallsBack(p))
                {
                    Ui.SameLine();
                    Ui.TextColored(Colors.Warn, "(shown: the plugin that replaces it is off)");
                }
                if (Ui.IsItemHovered())
                    _highlight = BoundsOf(p);
                PieceRow(p, custom);
                Ui.PopId();
            }
        }

        if (Ui.CollapsingHeader("Show hidden game parts and menus", TreeNodeFlags.DefaultOpen))
        {
            Ui.TextWrapped("Bring back any part of the game's own HUD or menus that is hidden, here or by a plugin that " +
                           "draws its own version (a chat box, skill bar or menu). The plugin keeps running; the game's own part shows too.");
            var hiddenPieces = _config.Pieces.Where(p => p.Hidden).ToList();
            foreach (var p in hiddenPieces)
            {
                Ui.PushId("unhide:" + p.Id);
                var show = false;
                if (Ui.Checkbox($"{p.Name} (hidden here)", ref show))
                {
                    PushUndo();
                    p.Hidden = false;
                    Changed();
                }
                Ui.PopId();
            }
            foreach (var (key, label) in _vanilla)
            {
                Ui.PushId("vanilla:" + key);
                var show = _config.ShowVanilla.Contains(key);
                if (Ui.Checkbox($"{label} ({key.Split('/')[0]})", ref show))
                {
                    if (show) _config.ShowVanilla.Add(key); else _config.ShowVanilla.Remove(key);
                    Changed();
                }
                if (Ui.IsItemHovered())
                    Ui.SetTooltip("Ticked: the game shows its own one again, next to the plugin's.");
                Ui.PopId();
            }
            // Asked for earlier, by a plugin that is off now: keep the choice, show it dimmed.
            foreach (var key in _config.ShowVanilla.Where(k => _vanilla.All(v => v.Key != k)).ToList())
            {
                Ui.PushId("vanilla-off:" + key);
                Ui.TextColored(Colors.Dim, $"{key}: shown (its plugin is off now)");
                Ui.SameLine();
                if (Ui.SmallButton("Forget"))
                {
                    _config.ShowVanilla.Remove(key);
                    Changed();
                }
                Ui.PopId();
            }
            if (hiddenPieces.Count == 0 && _vanilla.Count == 0)
                Ui.TextDisabled("Nothing of the game's is hidden right now.");
            else if (Ui.Button("Show them all"))
            {
                PushUndo();
                foreach (var p in hiddenPieces)
                    p.Hidden = false;
                foreach (var (key, _) in _vanilla)
                    if (!_config.ShowVanilla.Contains(key))
                        _config.ShowVanilla.Add(key);
                Changed();
            }
            Ui.Spacing();
        }

        if (Ui.CollapsingHeader("Plugin windows", TreeNodeFlags.DefaultOpen))
        {
            var drawn = HudLayout.DrawnPanels().Select(d => d.Key).ToHashSet();
            var any = false;
            foreach (var p in _config.Panels.ToList())
            {
                if (p.Key.StartsWith(_ctx.Manifest.InternalName + "/", StringComparison.Ordinal)
                    || (!_config.ShowLoose && p.Key.EndsWith("/#overlay", StringComparison.Ordinal)))
                    continue;
                var shown = drawn.Contains(p.Key);
                if (!shown && p.OffsetX == 0 && p.OffsetY == 0 && p.Scale == 1 && !p.Hidden)
                    continue;
                any = true;
                Ui.PushId(p.Key);
                Ui.TextColored(shown ? Colors.Text : Colors.Dim, PanelLabel(p.Key) + (shown ? "" : "  (not shown now)"));
                PanelRow(p);
                Ui.PopId();
            }
            if (!any)
                Ui.TextDisabled("Windows of other plugins (Custom HUD, Area Map, Ping...) show here while they are on screen.");
        }

        if (Ui.CollapsingHeader("Find more HUD pieces"))
        {
            Ui.TextWrapped("Pieces of the game's HUD that have no box yet, from what the game drew in the last second. " +
                           "Hover one to see it on screen and add it to give it a box.");
            var clips = HudLayout.RecentClips().Where(c => c.Group < 0 && c.Rect.Width > 0 && c.Rect.Height > 0
                && !(c.Rect.Width >= HudLayout.Width && c.Rect.Height >= HudLayout.Height)).Take(30).ToList();
            if (clips.Count == 0)
                Ui.TextDisabled("Nothing new drawn right now.");
            foreach (var c in clips)
            {
                var r = c.Rect;
                Ui.PushId($"{r.Left},{r.Top},{r.Right},{r.Bottom}");
                Ui.Text($"{r.Left},{r.Top}  {r.Width}x{r.Height}");
                if (Ui.IsItemHovered())
                    _highlight = r;
                Ui.SameLine();
                if (_config.Pieces.Count < HudLayout.MaxGroups && Ui.SmallButton("Add"))
                {
                    PushUndo();
                    _config.Pieces.Add(new PieceSetting
                    {
                        Id = $"custom-{r.Left}-{r.Top}-{r.Right}-{r.Bottom}",
                        Name = $"Piece {_config.Pieces.Count(p => p.Rect != null) + 1}",
                        Rect = new[] { r.Left, r.Top, r.Right, r.Bottom },
                    });
                    Changed();
                }
                Ui.PopId();
            }
        }

        Ui.Spacing();
        if (Ui.Button("Reset everything"))
        {
            PushUndo();
            foreach (var p in _config.Pieces.Where(p => !p.Locked))
                (p.OffsetX, p.OffsetY, p.Scale, p.Hidden) = (0, 0, 1, false);
            foreach (var p in _config.Panels.Where(p => !p.Locked))
                (p.OffsetX, p.OffsetY, p.Scale, p.Hidden) = (0, 0, 1, false);
            Changed();
        }
        if (Ui.IsItemHovered())
            Ui.SetTooltip("Puts every piece and window back where the game and its plugin draw it. Locked ones stay.");
        Ui.SameLine();
        Ui.BeginDisabled(_undo.Count == 0);
        if (Ui.Button("Undo"))
            Undo();
        Ui.EndDisabled();
    }

    private void PieceRow(PieceSetting p, bool custom)
    {
        var locked = p.Locked;
        if (Ui.Checkbox("Lock", ref locked))
        {
            p.Locked = locked;
            Changed();
        }
        Ui.SameLine();
        Ui.BeginDisabled(p.Locked);
        var scale = p.Scale * 100;
        Ui.SetNextItemWidth(160);
        if (Ui.SliderFloat("##size", ref scale, MinScale * 100, MaxScale * 100, "%.0f%%"))
        {
            p.Scale = Math.Clamp(scale / 100, MinScale, MaxScale);
            Changed();
        }
        Ui.SameLine();
        var hidden = p.Hidden;
        if (Ui.Checkbox("Hide", ref hidden))
        {
            p.Hidden = hidden;
            Changed();
        }
        Ui.SameLine();
        var click = p.Clickable;
        if (Ui.Checkbox("Clickable", ref click))
        {
            p.Clickable = click;
            Changed();
        }
        Ui.SameLine();
        if (Ui.SmallButton("Reset"))
        {
            PushUndo();
            (p.OffsetX, p.OffsetY, p.Scale, p.Hidden) = (0, 0, 1, false);
            Changed();
        }
        Ui.EndDisabled();
        if (custom)
        {
            Ui.SameLine();
            if (Ui.SmallButton("Remove"))
            {
                PushUndo();
                _config.Pieces.Remove(p);
                Changed();
            }
            var name = p.Name;
            Ui.SetNextItemWidth(160);
            if (Ui.InputText("Name", ref name, 48))
            {
                p.Name = name;
                Changed();
            }
        }
    }

    private void PanelRow(PanelSetting p)
    {
        var locked = p.Locked;
        if (Ui.Checkbox("Lock", ref locked))
        {
            p.Locked = locked;
            Changed();
        }
        Ui.SameLine();
        Ui.BeginDisabled(p.Locked);
        var scale = p.Scale * 100;
        Ui.SetNextItemWidth(160);
        if (Ui.SliderFloat("##size", ref scale, MinScale * 100, MaxScale * 100, "%.0f%%"))
        {
            p.Scale = Math.Clamp(scale / 100, MinScale, MaxScale);
            Changed();
        }
        Ui.SameLine();
        var hidden = p.Hidden;
        if (Ui.Checkbox("Hide", ref hidden))
        {
            p.Hidden = hidden;
            Changed();
        }
        Ui.SameLine();
        if (Ui.SmallButton("Reset"))
        {
            PushUndo();
            (p.OffsetX, p.OffsetY, p.Scale, p.Hidden) = (0, 0, 1, false);
            Changed();
        }
        Ui.EndDisabled();
    }
}
