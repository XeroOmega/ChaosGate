using System.Collections.Concurrent;
using System.Numerics;
using System.Runtime.InteropServices;
using System.Text.Json;
using ChaosGate;

namespace HudEditor;

public sealed partial class Plugin : IChaosPlugin
{
    private const uint WM_KEYDOWN = 0x100, WM_LBUTTONDOWN = 0x201, WM_LBUTTONUP = 0x202, WM_RBUTTONDOWN = 0x204,
        WM_MOUSEWHEEL = 0x20A;
    private const int VK_F7 = 0x76, VK_CONTROL = 0x11, VK_SHIFT = 0x10;
    private const float MinScale = 0.25f, MaxScale = 4f, Handle = 9f, SnapDistance = 8f;

    [LibraryImport("user32.dll")]
    private static partial short GetKeyState(int key);

    private PluginContext _ctx = null!;
    private Config _config = new();
    private double _saveDue = -1;
    private bool _dirty = true;

    // Edit mode, shown over the game; switched in the settings window or with Ctrl+F7.
    private bool _editing;
    private volatile bool _toggleRequested;
    private readonly ConcurrentQueue<(uint Msg, int Wheel)> _mouse = new();
    private bool _backdropHovered;
    private Vector2 _toolbarMin, _toolbarMax;
    private string? _selected;
    private Drag _drag;
    private readonly Stack<string> _undo = new();
    private HudRect? _highlight;

    private enum DragKind { None, Move, Corner }

    private struct Drag
    {
        public DragKind Kind;
        public string Id;
        public int Corner;
        public Vector2 StartMouse, StartOffset;
        public float StartScale;
        public Vector2 Fixed;
    }

    public bool HasSettings => true;

    public void Initialize(PluginContext context)
    {
        _ctx = context;
        _config = context.LoadConfig<Config>();
        Normalize();
        _stateFile = Path.GetFullPath(Path.Combine(context.ConfigDirectory, "..", "..", "plugins.json"));
        ReadEnabled();
        context.WindowMessage += OnWindowMessage;
        context.Update += OnUpdate;
    }

    public void Dispose()
    {
        _ctx.WindowMessage -= OnWindowMessage;
        _ctx.Update -= OnUpdate;
        if (_saveDue >= 0)
            Save();
        HudLayout.Clear();
        ClearPublishedForOthers();
        foreach (var key in _published)
            AppDomain.CurrentDomain.SetData(MovePrefix + key, null);
        _published.Clear();
    }

    // Self-placed panels: a plugin that draws its window where the editor says, so clicks follow it, publishes its stock
    // rect (window pixels, float[4] x, y, w, h) under SelfPlacedPrefix + key every frame; the editor answers with
    // float[4] offsetX, offsetY, scale, hidden (1 or 0) under MovePrefix + key and leaves the key out of SetPanels.
    private const string SelfPlacedPrefix = "HudEditor.SelfPlaced:", MovePrefix = "HudEditor.Move:";
    private readonly HashSet<string> _published = new();

    private static float[]? SelfPlaced(string key) =>
        AppDomain.CurrentDomain.GetData(SelfPlacedPrefix + key) is float[] { Length: 4 } r
        && r.All(float.IsFinite) && r[2] > 0 && r[3] > 0 ? r : null;

    private void PublishSelfPlaced()
    {
        foreach (var p in _config.Panels)
        {
            if (SelfPlaced(p.Key) == null)
            {
                if (_published.Remove(p.Key))
                {
                    AppDomain.CurrentDomain.SetData(MovePrefix + p.Key, null);
                    // The overlay moves it again from the next Apply.
                    _dirty = true;
                }
                continue;
            }
            AppDomain.CurrentDomain.SetData(MovePrefix + p.Key, new[] { p.OffsetX, p.OffsetY, p.Scale, p.Hidden ? 1f : 0f });
            // A plugin that starts placing itself after the last Apply (enabled or reloaded later) must leave SetPanels,
            // or its window would be moved twice.
            if (_published.Add(p.Key))
                _dirty = true;
        }
    }

    private void Normalize()
    {
        _config.ShowVanilla = (_config.ShowVanilla ?? new()).Where(k => !string.IsNullOrWhiteSpace(k)).Distinct().ToList();
        if (_config.Version < 2)
        {
            // 1.3.2: panels of plugins that were merged into UI Suite or renamed keep their place.
            MovePanels(_config.Panels);
            foreach (var preset in _config.Presets)
                MovePanels(preset.Panels);
            _config.Version = 2;
        }
        foreach (var b in BuiltIn.All)
            if (!_config.Pieces.Any(p => p.Id == b.Id))
                _config.Pieces.Add(new PieceSetting { Id = b.Id, Name = b.Name, Clickable = b.Clickable });
        _config.Pieces.RemoveAll(p => p.Rect is not { Length: 4 } && BuiltIn.All.All(b => b.Id != p.Id));
        foreach (var p in _config.Pieces)
            p.Scale = Math.Clamp(float.IsFinite(p.Scale) ? p.Scale : 1, MinScale, MaxScale);
        foreach (var p in _config.Panels)
            p.Scale = Math.Clamp(float.IsFinite(p.Scale) ? p.Scale : 1, MinScale, MaxScale);
        // Built-ins first, in their own order (it decides which wins the mouse where they overlap), then custom pieces.
        _config.Pieces = BuiltIn.All.Select(b => _config.Pieces.First(p => p.Id == b.Id))
            .Concat(_config.Pieces.Where(p => p.Rect != null && BuiltIn.All.All(b => b.Id != p.Id)))
            .Take(HudLayout.MaxGroups).ToList();
    }

    private static void MovePanels(List<PanelSetting> panels)
    {
        foreach (var p in panels.ToList())
        {
            foreach (var (from, to) in BuiltIn.RenamedPanels)
            {
                if (!p.Key.StartsWith(from, StringComparison.Ordinal))
                    continue;
                // The whole key for a window (UiSuite/Menu), the start of it for a plugin's prefix (SkillBar/).
                if (!from.EndsWith('/') && p.Key != from)
                    continue;
                var key = to + p.Key[from.Length..];
                if (panels.Any(o => o.Key == key))
                    break;
                p.Key = key;
                break;
            }
        }
    }

    // ---- For other plugins: locks, and game parts they hide ----------------------------------------------------------
    // HudEditor.Locked:<key> is true while the player has locked that window here, so a plugin that also lets its window
    // be dragged by itself stops that too. A plugin that hides a part of the game (its chat, prompt, menu) says so with
    // HudEditor.Vanilla:<plugin>/<id> = a label for the list; HudEditor.ShowVanilla:<plugin>/<id> = true asks it to let
    // the game show that part again. See HudEditorLink.cs for a drop-in helper.
    private const string LockedPrefix = "HudEditor.Locked:", VanillaPrefix = "HudEditor.Vanilla:", ShowVanillaPrefix = "HudEditor.ShowVanilla:";
    private readonly HashSet<string> _lockPublished = new();
    private readonly HashSet<string> _showPublished = new();
    private double _nextVanillaScan;

    /// <summary>Plugin-hidden game parts announced right now: key ("plugin/id") and label.</summary>
    private readonly List<(string Key, string Label)> _vanilla = new();

    private void PublishLocksAndVanilla()
    {
        var locked = _config.Panels.Where(p => p.Locked).Select(p => p.Key).ToHashSet();
        foreach (var key in _lockPublished.Where(k => !locked.Contains(k)).ToList())
        {
            AppDomain.CurrentDomain.SetData(LockedPrefix + key, null);
            _lockPublished.Remove(key);
        }
        foreach (var key in locked)
            if (_lockPublished.Add(key))
                AppDomain.CurrentDomain.SetData(LockedPrefix + key, true);

        var show = _config.ShowVanilla.ToHashSet();
        foreach (var key in _showPublished.Where(k => !show.Contains(k)).ToList())
        {
            AppDomain.CurrentDomain.SetData(ShowVanillaPrefix + key, null);
            _showPublished.Remove(key);
        }
        foreach (var key in show)
            if (_showPublished.Add(key))
                AppDomain.CurrentDomain.SetData(ShowVanillaPrefix + key, true);

        // Which plugins say they hide a game part: they list themselves under HudEditor.Vanilla (a string[] of
        // "plugin/id"), each with its label under HudEditor.Vanilla:<plugin/id>.
        if (_ctx.Game.Time < _nextVanillaScan)
            return;
        _nextVanillaScan = _ctx.Game.Time + 0.5;
        _vanilla.Clear();
        var keys = new SortedSet<string>(StringComparer.Ordinal);
        foreach (var name in _enabled)
            if (AppDomain.CurrentDomain.GetData(VanillaPrefix + name) is string[] list)
                foreach (var k in list)
                    keys.Add(k);
        foreach (var k in keys)
            if (AppDomain.CurrentDomain.GetData(VanillaPrefix + k) is string label && label.Length > 0)
                _vanilla.Add((k, label));
    }

    private void ClearPublishedForOthers()
    {
        foreach (var key in _lockPublished)
            AppDomain.CurrentDomain.SetData(LockedPrefix + key, null);
        foreach (var key in _showPublished)
            AppDomain.CurrentDomain.SetData(ShowVanillaPrefix + key, null);
        _lockPublished.Clear();
        _showPublished.Clear();
    }

    // Window thread: hand everything to the render thread.
    private void OnWindowMessage(WindowMessage m)
    {
        if (m.Msg == WM_KEYDOWN && (int)(m.WParam & 0xFF) == VK_F7 && _config.Hotkey && (m.LParam & (1L << 30)) == 0
            && !_ctx.Game.TextInputOpen && (GetKeyState(VK_CONTROL) & 0x8000) != 0)
        {
            _toggleRequested = true;
            m.Handled = true;
            return;
        }
        if (!_editing)
            return;
        if (m.Msg is WM_LBUTTONDOWN or WM_LBUTTONUP or WM_RBUTTONDOWN)
            _mouse.Enqueue((m.Msg, 0));
        else if (m.Msg == WM_MOUSEWHEEL)
            _mouse.Enqueue((m.Msg, (short)((m.WParam >> 16) & 0xFFFF)));
    }

    private void OnUpdate()
    {
        if (_toggleRequested)
        {
            _toggleRequested = false;
            SetEditing(!_editing);
        }
        if (_editing)
            HandleMouse();
        else
            _mouse.Clear();
        // First, so a panel that just started or stopped placing itself is in the same frame's Apply.
        PublishSelfPlaced();
        PublishLocksAndVanilla();
        if (_dirty)
        {
            _dirty = false;
            Apply();
        }
        if (_ctx.Game.Time >= _nextEnabledRead)
        {
            _nextEnabledRead = _ctx.Game.Time + 2;
            if (ReadEnabled() | ReplacesChanged())
                _dirty = true;
        }
        if (_saveDue >= 0 && _ctx.Game.Time >= _saveDue)
            Save();
    }

    // ---- Plugins that are on, for the fallback of hidden pieces -----------------------------------------------------

    private string _stateFile = "";
    private double _nextEnabledRead;
    private HashSet<string> _enabled = new(StringComparer.OrdinalIgnoreCase);
    private bool _enabledKnown;

    // ChaosGate's data\plugins.json lists the enabled plugins. True when the set changed.
    private bool ReadEnabled()
    {
        try
        {
            using var doc = JsonDocument.Parse(File.ReadAllText(_stateFile));
            var set = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            if (doc.RootElement.TryGetProperty("Enabled", out var list) && list.ValueKind == JsonValueKind.Array)
                foreach (var e in list.EnumerateArray())
                    if (e.GetString() is { Length: > 0 } name)
                        set.Add(name);
            var changed = !_enabledKnown || !set.SetEquals(_enabled);
            _enabled = set;
            _enabledKnown = true;
            return changed;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or JsonException)
        {
            // Unknown: keep the last set read; with none, hidden pieces stay as the player set them.
            return false;
        }
    }

    private List<string> EnabledNow() =>
        _enabled.Where(n => !n.Equals(_ctx.Manifest.InternalName, StringComparison.OrdinalIgnoreCase)).OrderBy(n => n).ToList();

    /// <summary>True when a hidden built-in piece shows anyway: some plugin that replaces it was on when it was hidden,
    /// and none of its replacers is on now.</summary>
    private bool FallsBack(PieceSetting p) =>
        p.Hidden && _enabledKnown && p.HiddenWith is { Count: > 0 } with
        && BuiltIn.Replacers.TryGetValue(p.Id, out var replacers)
        && replacers.Any(r => with.Contains(r, StringComparer.OrdinalIgnoreCase))
        && !replacers.Any(r => Replacing(r, p.Id));

    /// <summary>The plugin is on and draws its own version of the piece now. A plugin made of parts (UI Suite) says
    /// which pieces it replaces under <see cref="BuiltIn.ReplacesPrefix"/>.</summary>
    private bool Replacing(string plugin, string piece) =>
        _enabled.Contains(plugin)
        && (AppDomain.CurrentDomain.GetData(BuiltIn.ReplacesPrefix + plugin) is not string[] parts || parts.Contains(piece));

    // What the plugins made of parts said they replace, the last time it was looked at.
    private string _replacesSeen = "";

    private bool ReplacesChanged()
    {
        var now = string.Join(";", BuiltIn.Replacers.Values.SelectMany(v => v).Distinct().Order()
            .Select(n => n + "=" + (AppDomain.CurrentDomain.GetData(BuiltIn.ReplacesPrefix + n) is string[] a ? string.Join(",", a) : "*")));
        if (now == _replacesSeen)
            return false;
        _replacesSeen = now;
        return true;
    }

    // Hidden pieces remember what was on when they were hidden.
    private void NoteHidden()
    {
        foreach (var p in _config.Pieces)
        {
            if (!p.Hidden)
                p.HiddenWith = null;
            else if (p.HiddenWith == null && _enabledKnown)
                p.HiddenWith = EnabledNow();
        }
    }

    // ---- Presets ----------------------------------------------------------------------------------------------------

    private static T Copy<T>(T value) => JsonSerializer.Deserialize<T>(JsonSerializer.Serialize(value))!;

    private void SavePreset(string name)
    {
        name = name.Trim();
        if (name.Length == 0)
            return;
        NoteHidden();
        _config.Presets.RemoveAll(p => p.Name.Equals(name, StringComparison.OrdinalIgnoreCase));
        _config.Presets.Add(new Preset
        {
            Name = name,
            Pieces = Copy(_config.Pieces),
            Panels = Copy(_config.Panels.Where(p => p.OffsetX != 0 || p.OffsetY != 0 || p.Scale != 1 || p.Hidden).ToList()),
            Plugins = EnabledNow(),
        });
        _config.Presets.Sort((a, b) => string.Compare(a.Name, b.Name, StringComparison.CurrentCultureIgnoreCase));
        Changed();
    }

    // Windows of plugins that are off are kept and apply when the plugin is back; hidden game pieces whose replacing
    // plugin is off show (FallsBack); pieces moved off the picture come back to their stock place.
    private void LoadPreset(Preset preset)
    {
        PushUndo();
        // Locked pieces and windows stay as they are.
        var lockedPieces = _config.Pieces.Where(p => p.Locked).ToList();
        var lockedPanels = _config.Panels.Where(p => p.Locked).ToList();
        _config.Pieces = Copy(preset.Pieces).Where(p => lockedPieces.All(l => l.Id != p.Id)).Concat(lockedPieces).ToList();
        _config.Panels = Copy(preset.Panels).Where(p => lockedPanels.All(l => l.Key != p.Key)).Concat(lockedPanels).ToList();
        foreach (var p in _config.Pieces.Where(p => p.Hidden && p.HiddenWith == null))
            p.HiddenWith = preset.Plugins.ToList();
        Normalize();
        Changed();
    }

    // A piece whose moved bounds keep less than 64 HUD units on the picture goes back to its stock place.
    private static bool Rescue(PieceSetting p)
    {
        var b = BoundsOf(p);
        var left = b.Left + p.OffsetX;
        var top = b.Top + p.OffsetY;
        var right = left + b.Width * p.Scale;
        var bottom = top + b.Height * p.Scale;
        const float keep = 64;
        if (right >= keep && bottom >= keep && left <= HudLayout.Width - keep && top <= HudLayout.Height - keep)
            return false;
        (p.OffsetX, p.OffsetY) = (0, 0);
        return true;
    }

    private void SetEditing(bool on)
    {
        _editing = on;
        _drag = default;
        _mouse.Clear();
        if (!on)
            _selected = null;
    }

    // ---- Layout -----------------------------------------------------------------------------------------------------

    private static HudRect BoundsOf(PieceSetting p) =>
        p.Rect is { Length: 4 } r ? new HudRect(r[0], r[1], r[2], r[3]) : BuiltIn.All.First(b => b.Id == p.Id).Bounds;

    private static IReadOnlyList<HudClipRule> RulesOf(PieceSetting p) =>
        p.Rect is { Length: 4 } r ? new[] { HudClipRule.Exact(new HudRect(r[0], r[1], r[2], r[3])) }
            : BuiltIn.All.First(b => b.Id == p.Id).Rules;

    private void Apply()
    {
        NoteHidden();
        if (_config.Pieces.Count(Rescue) > 0)
            _saveDue = _ctx.Game.Time + 0.75;
        var groups = _config.Pieces.Select(p => new HudGroup
        {
            Bounds = BoundsOf(p),
            Rules = RulesOf(p),
            OffsetX = p.OffsetX,
            OffsetY = p.OffsetY,
            Scale = p.Scale,
            Interactive = p.Clickable,
            Hidden = p.Hidden && !FallsBack(p),
        }).ToList();
        HudLayout.Set(groups);
        HudLayout.SetPanels(_config.Panels
            .Where(p => (p.OffsetX != 0 || p.OffsetY != 0 || p.Scale != 1 || p.Hidden) && SelfPlaced(p.Key) == null
                        && (_config.ShowLoose || !p.Key.EndsWith("/#overlay", StringComparison.Ordinal)))
            .Select(p => new PanelMove(p.Key, p.OffsetX, p.OffsetY, p.Scale, p.Hidden)).ToList());
    }

    private void Changed(bool saveSoon = true)
    {
        _dirty = true;
        if (saveSoon)
            _saveDue = _ctx.Game.Time + 0.75;
    }

    private void Save()
    {
        _saveDue = -1;
        try { _ctx.SaveConfig(_config); }
        catch (Exception ex) { _ctx.Log.Error(ex, "layout could not be saved"); }
    }

    private void PushUndo()
    {
        _undo.Push(JsonSerializer.Serialize(_config));
        if (_undo.Count > 50)
        {
            var keep = _undo.Take(50).Reverse().ToList();
            _undo.Clear();
            foreach (var s in keep)
                _undo.Push(s);
        }
    }

    private void Undo()
    {
        if (_undo.Count == 0)
            return;
        var editingHotkey = _config.Hotkey;
        _config = JsonSerializer.Deserialize<Config>(_undo.Pop()) ?? _config;
        _config.Hotkey = editingHotkey;
        Normalize();
        Changed();
    }

    // ---- Elements: HUD pieces and plugin panels in screen pixels ----------------------------------------------------

    private sealed class Element
    {
        public required string Id;
        public required string Label;
        public Vector2 StockPos, StockSize;
        // The point the element scales around; its stock top-left unless the plugin draws outside its window's corner.
        public Vector2? AnchorAt;
        public PieceSetting? Piece;
        public PanelSetting? Panel;
        public Vector2 PixelsPerUnit = Vector2.One;

        public float Scale
        {
            get => Piece?.Scale ?? Panel!.Scale;
            set { if (Piece != null) Piece.Scale = value; else Panel!.Scale = value; }
        }

        public bool Hidden
        {
            get => Piece?.Hidden ?? Panel!.Hidden;
            set { if (Piece != null) Piece.Hidden = value; else Panel!.Hidden = value; }
        }

        public bool Locked
        {
            get => Piece?.Locked ?? Panel!.Locked;
            set { if (Piece != null) Piece.Locked = value; else Panel!.Locked = value; }
        }

        public Vector2 Offset
        {
            get => Piece != null ? new Vector2(Piece.OffsetX, Piece.OffsetY) * PixelsPerUnit : new Vector2(Panel!.OffsetX, Panel.OffsetY);
            set
            {
                if (Piece != null)
                    (Piece.OffsetX, Piece.OffsetY) = (value.X / PixelsPerUnit.X, value.Y / PixelsPerUnit.Y);
                else
                    (Panel!.OffsetX, Panel.OffsetY) = (value.X, value.Y);
            }
        }

        public Vector2 Anchor => AnchorAt ?? StockPos;
        public Vector2 Min => Anchor + Offset + (StockPos - Anchor) * Scale;
        public Vector2 Max => Min + StockSize * Scale;

        /// <summary>Moves the element so its top-left is at min, at its current scale.</summary>
        public void SetMin(Vector2 min) => Offset = min - Anchor - (StockPos - Anchor) * Scale;
        public bool Contains(Vector2 p) => p.X >= Min.X && p.Y >= Min.Y && p.X < Max.X && p.Y < Max.Y;
        public bool Moved => Offset != Vector2.Zero || Scale != 1 || Hidden;
    }

    private (Vector2 Pos, Vector2 Size) Area()
    {
        var a = HudLayout.ScreenArea;
        return a.Size.X > 0 && a.Size.Y > 0 ? a : (Vector2.Zero, Ui.DisplaySize);
    }

    private List<Element> Elements(bool onlyDrawn)
    {
        var (areaPos, areaSize) = Area();
        var ppu = areaSize / new Vector2(HudLayout.Width, HudLayout.Height);
        var list = new List<Element>();
        var drawn = HudLayout.DrawnGroups;
        for (var i = 0; i < _config.Pieces.Count; i++)
        {
            var p = _config.Pieces[i];
            if (onlyDrawn && (drawn & (1u << i)) == 0)
                continue;
            // Where the HUD has the piece now, after Fragment Ultrawide's moves when it is on.
            var (l, t, r, bo) = HudLayout.StockRect(i);
            if (r <= l || bo <= t)
            {
                var b = BoundsOf(p);
                (l, t, r, bo) = (b.Left, b.Top, b.Right, b.Bottom);
            }
            list.Add(new Element
            {
                Id = "hud:" + p.Id,
                Label = p.Name,
                StockPos = areaPos + new Vector2(l, t) * ppu,
                StockSize = new Vector2(r - l, bo - t) * ppu,
                Piece = p,
                PixelsPerUnit = ppu,
            });
        }
        var drawnPanels = HudLayout.DrawnPanels();
        foreach (var d in drawnPanels)
        {
            if (d.Plugin == _ctx.Manifest.InternalName || d.Size.X < 2 || d.Size.Y < 2)
                continue;
            // Drawing outside any window (name plates, markers in the world) spans the screen; only on request.
            if (d.Window == "#overlay" && !_config.ShowLoose)
                continue;
            var setting = _config.Panels.FirstOrDefault(p => p.Key == d.Key);
            if (setting == null)
            {
                setting = new PanelSetting { Key = d.Key };
                _config.Panels.Add(setting);
            }
            // A self-placed panel is drawn already moved; its own stock rect is the one to edit from.
            var self = SelfPlaced(d.Key);
            list.Add(new Element
            {
                Id = "panel:" + d.Key,
                Label = PanelLabel(d.Key),
                StockPos = self != null ? new Vector2(self[0], self[1]) : d.Pos,
                StockSize = self != null ? new Vector2(self[2], self[3]) : d.Size,
                AnchorAt = self != null ? null : d.Anchor,
                Panel = setting,
            });
        }
        // Self-placed panels that are hidden are not drawn, but stay editable.
        foreach (var p in _config.Panels)
        {
            if (list.Any(e => e.Panel == p) || SelfPlaced(p.Key) is not { } r)
                continue;
            list.Add(new Element
            {
                Id = "panel:" + p.Key,
                Label = PanelLabel(p.Key),
                StockPos = new Vector2(r[0], r[1]),
                StockSize = new Vector2(r[2], r[3]),
                Panel = p,
            });
        }
        return list;
    }

    private static string PanelLabel(string key)
    {
        var slash = key.IndexOf('/');
        var plugin = slash > 0 ? key[..slash] : key;
        var window = slash > 0 ? key[(slash + 1)..] : "";
        // ImGui ids after ## or ### are not shown; with no shown name, the id is the best name there is.
        var hash = window.IndexOf("##", StringComparison.Ordinal);
        if (hash >= 0)
        {
            var id = window[hash..].TrimStart('#');
            window = window[..hash].Trim();
            if (window.Length == 0)
                window = id;
        }
        if (window == "overlay" || window == "#overlay")
            window = "loose drawing";
        window = window.Replace('-', ' ').Replace('_', ' ');
        return string.IsNullOrWhiteSpace(window) ? plugin : $"{plugin}: {window}";
    }

    // ---- Mouse in edit mode -----------------------------------------------------------------------------------------

    private void HandleMouse()
    {
        var mouse = Ui.MousePos;
        var elements = Elements(onlyDrawn: true);
        // Other plugins' windows may lie over their own boxes and take the hover from the backdrop, so only the toolbar
        // and, while it is open, ChaosGate's menu keep clicks for themselves.
        var free = _ctx.Game.OverlayMenuOpen
            ? _backdropHovered
            : !(mouse.X >= _toolbarMin.X && mouse.Y >= _toolbarMin.Y && mouse.X < _toolbarMax.X && mouse.Y < _toolbarMax.Y);
        while (_mouse.TryDequeue(out var e))
        {
            switch (e.Msg)
            {
                case WM_LBUTTONDOWN when free:
                    StartDrag(elements, mouse);
                    break;
                case WM_LBUTTONUP:
                    if (_drag.Kind != DragKind.None)
                        Changed();
                    _drag = default;
                    break;
                case WM_RBUTTONDOWN when free:
                    if (Under(elements, mouse) is { Locked: false } reset)
                    {
                        PushUndo();
                        reset.Offset = Vector2.Zero;
                        reset.Scale = 1;
                        reset.Hidden = false;
                        _selected = reset.Id;
                        Changed();
                    }
                    break;
                case WM_MOUSEWHEEL when free && _drag.Kind == DragKind.None:
                    if (Under(elements, mouse) is { Locked: false } wheel)
                    {
                        if (_selected != wheel.Id || _undo.Count == 0)
                            PushUndo();
                        _selected = wheel.Id;
                        var s0 = wheel.Scale;
                        var s1 = Math.Clamp(s0 * MathF.Pow(1.06f, e.Wheel / 120f), MinScale, MaxScale);
                        // Keep the point under the mouse in place.
                        var min = mouse - (mouse - wheel.Min) * (s1 / s0);
                        wheel.Scale = s1;
                        wheel.SetMin(min);
                        Changed();
                    }
                    break;
            }
        }
        if (_drag.Kind != DragKind.None && elements.FirstOrDefault(x => x.Id == _drag.Id) is { } el)
            UpdateDrag(el, elements, mouse);
    }

    private Element? Under(List<Element> elements, Vector2 p) =>
        elements.Where(e => e.Contains(p)).OrderBy(e => (e.Max.X - e.Min.X) * (e.Max.Y - e.Min.Y)).FirstOrDefault();

    private static Vector2 Corner(Element e, int i) => i switch
    {
        0 => e.Min,
        1 => new Vector2(e.Max.X, e.Min.Y),
        2 => e.Max,
        _ => new Vector2(e.Min.X, e.Max.Y),
    };

    private void StartDrag(List<Element> elements, Vector2 mouse)
    {
        // Corner handles of the selected element come first, then any element's corners, then bodies.
        var ordered = elements.OrderBy(e => e.Id == _selected ? 0 : 1).ToList();
        foreach (var e in ordered.Where(e => !e.Locked))
            for (var c = 0; c < 4; c++)
                if (Vector2.Distance(Corner(e, c), mouse) <= Handle * 1.4f)
                {
                    PushUndo();
                    _selected = e.Id;
                    _drag = new Drag
                    {
                        Kind = DragKind.Corner, Id = e.Id, Corner = c, StartMouse = mouse, StartOffset = e.Offset,
                        StartScale = e.Scale, Fixed = Corner(e, (c + 2) % 4),
                    };
                    return;
                }
        if (Under(elements, mouse) is { } hit)
        {
            if (hit.Locked)
            {
                // Locked: it can be selected (to unlock it in the toolbar) but not moved.
                _selected = hit.Id;
                return;
            }
            PushUndo();
            _selected = hit.Id;
            _drag = new Drag { Kind = DragKind.Move, Id = hit.Id, StartMouse = mouse, StartOffset = hit.Offset, StartScale = hit.Scale };
            return;
        }
        _selected = null;
    }

    private void UpdateDrag(Element e, List<Element> elements, Vector2 mouse)
    {
        var snap = _config.Snap && (GetKeyState(VK_SHIFT) & 0x8000) == 0;
        if (_drag.Kind == DragKind.Move)
        {
            e.Offset = _drag.StartOffset + (mouse - _drag.StartMouse);
            if (snap)
                e.Offset += SnapMove(e, elements);
        }
        else
        {
            // Uniform scale with the opposite corner held still.
            var right = _drag.Corner is 1 or 2;
            var down = _drag.Corner is 2 or 3;
            var dir = new Vector2(right ? 1 : -1, down ? 1 : -1);
            var v = (mouse - _drag.Fixed) * dir;
            var size = e.StockSize;
            var s = Vector2.Dot(v, size) / Math.Max(1f, Vector2.Dot(size, size));
            s = Math.Clamp(s, MinScale, MaxScale);
            if (snap)
                s = SnapScale(s, e, elements, right, down);
            var newSize = size * s;
            var min = new Vector2(right ? _drag.Fixed.X : _drag.Fixed.X - newSize.X, down ? _drag.Fixed.Y : _drag.Fixed.Y - newSize.Y);
            e.Scale = s;
            e.SetMin(min);
        }
        _dirty = true;
    }

    private IEnumerable<float> Lines(Element self, List<Element> elements, bool x)
    {
        var (pos, size) = Area();
        yield return x ? pos.X : pos.Y;
        yield return x ? pos.X + size.X : pos.Y + size.Y;
        yield return x ? pos.X + size.X / 2 : pos.Y + size.Y / 2;
        foreach (var o in elements)
        {
            if (o.Id == self.Id || o.Hidden)
                continue;
            yield return x ? o.Min.X : o.Min.Y;
            yield return x ? o.Max.X : o.Max.Y;
        }
    }

    private Vector2 SnapMove(Element e, List<Element> elements)
    {
        float Best(float a, float b, float mid, bool x)
        {
            var best = 0f;
            var bestDist = SnapDistance;
            foreach (var l in Lines(e, elements, x))
                foreach (var edge in new[] { a, b, mid })
                    if (MathF.Abs(l - edge) < bestDist)
                        (best, bestDist) = (l - edge, MathF.Abs(l - edge));
            return best;
        }
        var min = e.Min;
        var max = e.Max;
        return new Vector2(Best(min.X, max.X, (min.X + max.X) / 2, true), Best(min.Y, max.Y, (min.Y + max.Y) / 2, false));
    }

    private float SnapScale(float s, Element e, List<Element> elements, bool right, bool down)
    {
        if (MathF.Abs(s - 1) < 0.03f)
            return 1;
        // The moving corner snaps to a nearby line on either axis.
        var size = e.StockSize;
        var best = s;
        var bestDist = SnapDistance;
        foreach (var l in Lines(e, elements, true))
        {
            var cand = (right ? l - _drag.Fixed.X : _drag.Fixed.X - l) / Math.Max(1f, size.X);
            var dist = MathF.Abs(cand - s) * size.X;
            if (cand >= MinScale && cand <= MaxScale && dist < bestDist)
                (best, bestDist) = (cand, dist);
        }
        foreach (var l in Lines(e, elements, false))
        {
            var cand = (down ? l - _drag.Fixed.Y : _drag.Fixed.Y - l) / Math.Max(1f, size.Y);
            var dist = MathF.Abs(cand - s) * size.Y;
            if (cand >= MinScale && cand <= MaxScale && dist < bestDist)
                (best, bestDist) = (cand, dist);
        }
        return best;
    }
}
