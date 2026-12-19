using System.Numerics;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.Loader;

namespace ChaosGate;

/// <summary>A rect in the game's HUD space, 4096 by 3584 units over the game's picture. Right and bottom are exclusive.</summary>
public readonly record struct HudRect(int Left, int Top, int Right, int Bottom)
{
    public int Width => Right - Left;
    public int Height => Bottom - Top;
}

/// <summary>Matches the game's HUD clip rects whose edges each lie within a range, in HUD units.</summary>
public readonly record struct HudClipRule(
    int MinLeft, int MaxLeft, int MinTop, int MaxTop, int MinRight, int MaxRight, int MinBottom, int MaxBottom)
{
    /// <summary>Matches exactly this clip rect.</summary>
    public static HudClipRule Exact(HudRect r) => new(r.Left, r.Left, r.Top, r.Top, r.Right, r.Right, r.Bottom, r.Bottom);

    /// <summary>Matches any clip rect that lies wholly inside the area.</summary>
    public static HudClipRule Inside(HudRect area) =>
        new(area.Left, area.Right, area.Top, area.Bottom, area.Left, area.Right, area.Top, area.Bottom);
}

/// <summary>One movable part of the HUD: the clip rects it is drawn with, and where and how large to draw it.</summary>
public sealed class HudGroup
{
    /// <summary>Where the group sits in the stock HUD; it scales around its top-left corner. Mouse input inside the moved
    /// bounds goes to the stock place when <see cref="Interactive"/> is set.</summary>
    public HudRect Bounds { get; set; }
    /// <summary>The game's clip rects that belong to this group, up to 16.</summary>
    public IReadOnlyList<HudClipRule> Rules { get; set; } = Array.Empty<HudClipRule>();
    /// <summary>Move, in HUD units.</summary>
    public float OffsetX { get; set; }
    public float OffsetY { get; set; }
    /// <summary>Size, 0.25 to 4.</summary>
    public float Scale { get; set; } = 1f;
    public bool Interactive { get; set; } = true;
    public bool Hidden { get; set; }
}

/// <summary>Moves, scales or hides one plugin panel: a window a plugin draws, keyed "&lt;InternalName&gt;/&lt;window name&gt;",
/// or everything it draws over the screen outside its windows, "&lt;InternalName&gt;/#overlay". Window coordinates; the
/// panel scales around its top-left corner. Only the picture moves: clicks still reach the panel where its plugin put it.</summary>
public readonly record struct PanelMove(string Key, float OffsetX, float OffsetY, float Scale = 1f, bool Hidden = false);

/// <summary>A panel drawn in the last frame, where its plugin drew it: the bounds of what it drew, and the point a
/// <see cref="PanelMove"/> scales it around (its window's top-left).</summary>
public readonly record struct DrawnPanel(string Key, Vector2 Pos, Vector2 Size, Vector2 Anchor)
{
    public string Plugin => Key[..Math.Max(0, Key.IndexOf('/'))];
    public string Window => Key[(Key.IndexOf('/') + 1)..];
}

/// <summary>A clip rect the game drew its HUD with recently, for finding parts that no group covers yet.</summary>
public readonly record struct HudClip(HudRect Rect, uint Hits, int Group);

public enum HudLayoutStatus
{
    /// <summary>Turned off with [hudlayout] enabled=0 in overlay.ini.</summary>
    Off = 0,
    Ready = 1,
    /// <summary>Not used since groups move on top of Fragment Ultrawide.</summary>
    UltrawideOn = 2,
    /// <summary>The renderer's hooks are not in yet (before the game draws its first frame).</summary>
    Starting = 3,
    /// <summary>Another plugin owns the layout.</summary>
    OtherPlugin = 4,
    Unavailable = 5,
}

/// <summary>Moves, scales and hides parts of the game's HUD (API level 23). The game draws each part of its HUD with its
/// own clip rect; a <see cref="HudGroup"/> names those rects, and ChaosGate draws them elsewhere. Game memory is not
/// changed. The first plugin to set a layout owns it until <see cref="Clear"/> or unload.</summary>
public static unsafe class HudLayout
{
    public const int Width = 4096, Height = 3584, MaxGroups = 24;

    private static readonly object Lock = new();
    private static PluginLoadContext? _owner;

    /// <summary>Replaces the layout, from the next frame. Any thread. False when another plugin owns it or the overlay
    /// refused it (see <see cref="Status"/>); an empty list clears it.</summary>
    [MethodImpl(MethodImplOptions.NoInlining)]
    public static bool Set(IReadOnlyList<HudGroup> groups)
    {
        var caller = AssemblyLoadContext.GetLoadContext(Assembly.GetCallingAssembly()) as PluginLoadContext;
        if (caller is { Released: true } || Native.Api == null || groups.Count > MaxGroups)
            return false;
        var native = new NativeHudGroup[groups.Count];
        for (var i = 0; i < groups.Count; i++)
        {
            var g = groups[i];
            if (g.Rules.Count is 0 or > NativeHudGroup.MaxRules)
                return false;
            ref var n = ref native[i];
            n.OffsetX = g.OffsetX;
            n.OffsetY = g.OffsetY;
            n.Scale = g.Scale;
            n.Flags = (g.Interactive ? 1u : 0u) | (g.Hidden ? 2u : 0u);
            (n.Left, n.Top, n.Right, n.Bottom) = (g.Bounds.Left, g.Bounds.Top, g.Bounds.Right, g.Bounds.Bottom);
            n.RuleCount = (uint)g.Rules.Count;
            for (var r = 0; r < g.Rules.Count; r++)
            {
                var rule = g.Rules[r];
                var o = r * 8;
                n.Rules[o] = rule.MinLeft; n.Rules[o + 1] = rule.MaxLeft;
                n.Rules[o + 2] = rule.MinTop; n.Rules[o + 3] = rule.MaxTop;
                n.Rules[o + 4] = rule.MinRight; n.Rules[o + 5] = rule.MaxRight;
                n.Rules[o + 6] = rule.MinBottom; n.Rules[o + 7] = rule.MaxBottom;
            }
        }
        lock (Lock)
        {
            if (_owner != null && _owner != caller)
                return false;
            byte ok;
            fixed (NativeHudGroup* p = native)
                ok = Native.Api->HudLayoutSet(p, (uint)native.Length, (uint)sizeof(NativeHudGroup));
            if (ok == 0)
                return false;
            _owner = native.Length == 0 ? null : caller;
            return true;
        }
    }

    /// <summary>Puts the HUD back where the game draws it, if the calling plugin owns the layout.</summary>
    [MethodImpl(MethodImplOptions.NoInlining)]
    public static void Clear()
    {
        var caller = AssemblyLoadContext.GetLoadContext(Assembly.GetCallingAssembly()) as PluginLoadContext;
        lock (Lock)
        {
            if (_owner == caller)
                ClearLocked();
            if (_panelOwner == caller)
                ClearPanelsLocked();
        }
    }

    public static HudLayoutStatus Status
    {
        [MethodImpl(MethodImplOptions.NoInlining)]
        get
        {
            var caller = AssemblyLoadContext.GetLoadContext(Assembly.GetCallingAssembly()) as PluginLoadContext;
            lock (Lock)
                if (_owner != null && _owner != caller)
                    return HudLayoutStatus.OtherPlugin;
            if (Native.Api == null)
                return HudLayoutStatus.Unavailable;
            var s = Native.Api->HudLayoutState();
            return s <= 3 ? (HudLayoutStatus)s : HudLayoutStatus.Unavailable;
        }
    }

    /// <summary>Bit i is set when group i of the current layout was drawn in the last half second.</summary>
    public static uint DrawnGroups => Native.Api == null ? 0 : Native.Api->HudLayoutSeenGroups();

    /// <summary>HUD clip rects drawn in the last second, most drawn first, with the group each matched (-1 none). Asking
    /// turns on clip recording for three seconds, so call it every frame while the list is shown.</summary>
    public static IReadOnlyList<HudClip> RecentClips()
    {
        if (Native.Api == null)
            return Array.Empty<HudClip>();
        const int max = 96;
        var buf = stackalloc NativeHudSeen[max];
        var n = (int)Native.Api->HudLayoutSeenClips(buf, max);
        var list = new HudClip[n];
        for (var i = 0; i < n; i++)
            list[i] = new HudClip(new HudRect(buf[i].Left, buf[i].Top, buf[i].Right, buf[i].Bottom), buf[i].Hits, buf[i].Group);
        return list;
    }

    /// <summary>Where the HUD space lies on screen, in window coordinates (render thread): the game's picture, or the
    /// whole window while Fragment Ultrawide moves the HUD.</summary>
    public static (Vector2 Pos, Vector2 Size) ScreenArea
    {
        get
        {
            var info = ReadInfo();
            return info.HasValue && info.Value.AreaWidth > 0 && info.Value.AreaHeight > 0
                ? (new Vector2(info.Value.AreaX, info.Value.AreaY), new Vector2(info.Value.AreaWidth, info.Value.AreaHeight))
                : (Vector2.Zero, Ui.DisplaySize);
        }
    }

    /// <summary>True while Fragment Ultrawide moves the HUD; groups then move from where it puts them.</summary>
    public static bool UltrawideActive => ReadInfo() is { Ultrawide: not 0 };

    /// <summary>Where group i of the current layout sits in the stock HUD (HUD units), after Fragment Ultrawide's moves
    /// while it is on. Render thread.</summary>
    public static (float Left, float Top, float Right, float Bottom) StockRect(int group)
    {
        if (group < 0 || group >= MaxGroups || ReadInfo() is not { } info)
            return default;
        return (info.Stock[group * 4], info.Stock[group * 4 + 1], info.Stock[group * 4 + 2], info.Stock[group * 4 + 3]);
    }

    private static NativeHudInfo? ReadInfo()
    {
        if (Native.Api == null)
            return null;
        NativeHudInfo info;
        return Native.Api->HudLayoutInfo(&info, (uint)sizeof(NativeHudInfo)) != 0 ? info : null;
    }

    /// <summary>Replaces the plugin panel moves (render thread). False when another plugin owns the layout.</summary>
    [MethodImpl(MethodImplOptions.NoInlining)]
    public static bool SetPanels(IReadOnlyList<PanelMove> moves)
    {
        var caller = AssemblyLoadContext.GetLoadContext(Assembly.GetCallingAssembly()) as PluginLoadContext;
        if (caller is { Released: true } || Native.Api == null || moves.Count > 256)
            return false;
        var native = new NativePanelMove[moves.Count];
        for (var i = 0; i < moves.Count; i++)
        {
            var m = moves[i];
            var key = System.Text.Encoding.UTF8.GetBytes(m.Key);
            if (key.Length is 0 or > 127)
                return false;
            ref var n = ref native[i];
            fixed (byte* k = n.Key)
                key.CopyTo(new Span<byte>(k, 128));
            n.OffsetX = m.OffsetX;
            n.OffsetY = m.OffsetY;
            n.Scale = m.Scale;
            n.Flags = m.Hidden ? 2u : 0u;
        }
        lock (Lock)
        {
            if (_panelOwner != null && _panelOwner != caller)
                return false;
            byte ok;
            fixed (NativePanelMove* p = native)
                ok = Native.Api->UiPanelsSet(p, (uint)native.Length, (uint)sizeof(NativePanelMove));
            if (ok == 0)
                return false;
            _panelOwner = native.Length == 0 ? null : caller;
            return true;
        }
    }

    /// <summary>Plugin panels drawn in the last frame, where their plugins drew them (render thread).</summary>
    public static IReadOnlyList<DrawnPanel> DrawnPanels()
    {
        if (Native.Api == null)
            return Array.Empty<DrawnPanel>();
        const int max = 256;
        var buf = new NativePanel[max];
        uint n;
        fixed (NativePanel* p = buf)
            n = Native.Api->UiPanelsSeen(p, max);
        var list = new DrawnPanel[n];
        for (var i = 0; i < n; i++)
            fixed (byte* k = buf[i].Key)
                list[i] = new DrawnPanel(new string((sbyte*)k), buf[i].Pos, buf[i].Size, buf[i].Anchor);
        return list;
    }

    // UTF-8, NUL-terminated, at most 63 bytes, for uiPanelsBegin.
    internal static byte[] OwnerKey(string internalName)
    {
        var b = System.Text.Encoding.UTF8.GetBytes(internalName);
        var n = Math.Min(b.Length, 63);
        var r = new byte[n + 1];
        Array.Copy(b, r, n);
        return r;
    }

    private static PluginLoadContext? _panelOwner;

    private static void ClearLocked()
    {
        _owner = null;
        if (Native.Api != null)
            Native.Api->HudLayoutSet(null, 0, (uint)sizeof(NativeHudGroup));
    }

    private static void ClearPanelsLocked()
    {
        _panelOwner = null;
        if (Native.Api != null)
            Native.Api->UiPanelsSet(null, 0, (uint)sizeof(NativePanelMove));
    }

    internal static void Release(PluginLoadContext alc)
    {
        lock (Lock)
        {
            if (_owner == alc)
                ClearLocked();
            if (_panelOwner == alc)
                ClearPanelsLocked();
        }
    }
}
