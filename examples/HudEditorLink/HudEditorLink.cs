// HudEditorLink: drop this one file into your ChaosGate plugin to work with the HUD Layout Editor (1.4.0 or later).
// MIT licence. It needs nothing but .NET: everything goes through AppDomain data, so your plugin still loads and works
// unchanged when the editor isn't installed.
//
// What your plugin gets:
//   - Its window gets a box in the editor that the player can move, size, hide and lock, and your window really moves
//     there (clicks included), because your plugin places it itself with what Place() returns.
//   - Lock: while the player locks your window in the editor, Locked is true: stop your own dragging then.
//   - Game parts you hide (a chat, a prompt, a menu you replace): announce them with HidesGamePart(), and check
//     ShowGamePart() before you hide them, so the player can bring the game's own one back from the editor.
//
// Use:
//   var link = new HudEditorLink(context.Manifest.InternalName);               // once, in Initialize
//   var w = link.Window("My Window");                                            // once per window, same name as Ui.Begin
//   // every frame, before Ui.Begin:
//   var (pos, size, hidden) = w.Place(stockPos, stockSize);                       // your own place and size
//   if (!hidden) { Ui.SetNextWindowPos(pos, Cond.Always); Ui.SetNextWindowSize(size, Cond.Always); Ui.Begin("My Window", ...); }
//   if (!w.Locked) { /* allow your own dragging */ }
//   link.HidesGamePart("chat", "The game's chat");                               // while you hide it
//   bool hideIt = myOption && !link.ShowGamePart("chat");
//   link.Dispose();                                                              // in Dispose
using System.Numerics;

public sealed class HudEditorLink : IDisposable
{
    private readonly string _plugin;
    private readonly List<LinkedWindow> _windows = new();
    private readonly Dictionary<string, string> _parts = new();

    public HudEditorLink(string pluginInternalName) => _plugin = pluginInternalName;

    /// <summary>A window of yours, keyed "&lt;plugin&gt;/&lt;window name&gt;" in the editor (the name before any ## in Ui.Begin).</summary>
    public LinkedWindow Window(string windowName)
    {
        var w = new LinkedWindow(_plugin + "/" + windowName);
        _windows.Add(w);
        return w;
    }

    /// <summary>Say, every frame or whenever it changes, that you hide a part of the game (id is yours; label is shown
    /// in the editor's "Show hidden game parts" list). Pass null to stop.</summary>
    public void HidesGamePart(string id, string? label)
    {
        if (label == null)
            _parts.Remove(id);
        else
            _parts[id] = label;
        AppDomain.CurrentDomain.SetData("HudEditor.Vanilla:" + _plugin + "/" + id, label);
        AppDomain.CurrentDomain.SetData("HudEditor.Vanilla:" + _plugin, _parts.Keys.Select(k => _plugin + "/" + k).ToArray());
    }

    /// <summary>True while the player asked, in the editor, for the game's own part to show.</summary>
    public bool ShowGamePart(string id) => AppDomain.CurrentDomain.GetData("HudEditor.ShowVanilla:" + _plugin + "/" + id) is true;

    public void Dispose()
    {
        foreach (var w in _windows)
            w.Clear();
        foreach (var id in _parts.Keys)
            AppDomain.CurrentDomain.SetData("HudEditor.Vanilla:" + _plugin + "/" + id, null);
        AppDomain.CurrentDomain.SetData("HudEditor.Vanilla:" + _plugin, null);
        _parts.Clear();
    }

    public sealed class LinkedWindow
    {
        public string Key { get; }
        internal LinkedWindow(string key) => Key = key;

        /// <summary>The player locked this window in the editor: don't let it be dragged.</summary>
        public bool Locked => AppDomain.CurrentDomain.GetData("HudEditor.Locked:" + Key) is true;

        /// <summary>Offset (pixels), scale and hidden as the editor has them; (0, 0), 1, false without the editor.</summary>
        public (Vector2 Offset, float Scale, bool Hidden) Move =>
            AppDomain.CurrentDomain.GetData("HudEditor.Move:" + Key) is float[] { Length: 4 } m && m.All(float.IsFinite)
                ? (new Vector2(m[0], m[1]), Math.Clamp(m[2], 0.25f, 4f), m[3] != 0)
                : (Vector2.Zero, 1f, false);

        /// <summary>Every frame: tells the editor where you would draw the window (window pixels), and returns where to
        /// draw it after the player's move.</summary>
        public (Vector2 Pos, Vector2 Size, bool Hidden) Place(Vector2 stockPos, Vector2 stockSize)
        {
            AppDomain.CurrentDomain.SetData("HudEditor.SelfPlaced:" + Key, new[] { stockPos.X, stockPos.Y, stockSize.X, stockSize.Y });
            var (offset, scale, hidden) = Move;
            return (stockPos + offset, stockSize * scale, hidden);
        }

        internal void Clear() => AppDomain.CurrentDomain.SetData("HudEditor.SelfPlaced:" + Key, null);
    }
}
