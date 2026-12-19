using ChaosGate;

namespace HudEditor;

// Saved to data\pluginConfigs\HudEditor\config.json.
public sealed class Config
{
    public int Version { get; set; } = 1;
    public bool Snap { get; set; } = true;
    public bool Hotkey { get; set; } = true;
    /// <summary>Also edit what plugins draw outside their windows.</summary>
    public bool ShowLoose { get; set; }
    public List<PieceSetting> Pieces { get; set; } = new();
    public List<PanelSetting> Panels { get; set; } = new();
    public List<Preset> Presets { get; set; } = new();
    /// <summary>Game HUD parts and menus that plugins hide (they say so under HudEditor.Vanilla:&lt;id&gt;) which the
    /// player wants the game to show anyway (1.4.0).</summary>
    public List<string> ShowVanilla { get; set; } = new();
}

/// <summary>A saved layout. Loading it replaces the pieces and windows of the current layout.</summary>
public sealed class Preset
{
    public string Name { get; set; } = "";
    public List<PieceSetting> Pieces { get; set; } = new();
    public List<PanelSetting> Panels { get; set; } = new();
    /// <summary>Plugins that were enabled when it was saved, for the list.</summary>
    public List<string> Plugins { get; set; } = new();
}

/// <summary>One part of the game's HUD. Built-in pieces keep only their id and placement here; their clip rules come
/// from <see cref="BuiltIn"/>, so a plugin update can fix them. Custom pieces carry their own rect.</summary>
public sealed class PieceSetting
{
    public string Id { get; set; } = "";
    public string Name { get; set; } = "";
    /// <summary>Move in HUD units (4096 x 3584 over the picture).</summary>
    public float OffsetX { get; set; }
    public float OffsetY { get; set; }
    public float Scale { get; set; } = 1f;
    public bool Hidden { get; set; }
    public bool Clickable { get; set; }
    /// <summary>Kept where it is: the editor doesn't move, size or reset it (1.4.0).</summary>
    public bool Locked { get; set; }
    /// <summary>Plugins enabled when the piece was hidden. While every plugin known to replace it that was among them
    /// is off, the piece shows again, so turning off a chat or HUD mod never leaves the game without that part.</summary>
    public List<string>? HiddenWith { get; set; }
    /// <summary>Custom pieces: left, top, right, bottom of the clip rect, matched exactly.</summary>
    public int[]? Rect { get; set; }
}

/// <summary>A window or overlay of another plugin, keyed "&lt;plugin&gt;/&lt;window&gt;".</summary>
public sealed class PanelSetting
{
    public string Key { get; set; } = "";
    /// <summary>Move in window pixels.</summary>
    public float OffsetX { get; set; }
    public float OffsetY { get; set; }
    public float Scale { get; set; } = 1f;
    public bool Hidden { get; set; }
    /// <summary>Kept where it is: the editor doesn't move, size or reset it, and a plugin that places its own window
    /// is told (HudEditor.Locked:&lt;key&gt;) so its own dragging stops too (1.4.0).</summary>
    public bool Locked { get; set; }
}

/// <summary>The game's HUD parts that draw with their own clip rects, from the client's HUD layout (the same rects
/// Fragment Ultrawide moves).</summary>
public static class BuiltIn
{
    public sealed record Piece(string Id, string Name, HudRect Bounds, HudClipRule[] Rules, bool Clickable);

    /// <summary>Plugins that draw their own version of a built-in piece, so hiding the game's one is safe only while
    /// one of them is on.</summary>
    public static readonly Dictionary<string, string[]> Replacers = new()
    {
        ["chat"] = new[] { "ChatboxReplacer", "UiSuite" },
        ["status"] = new[] { "PartyHud", "StatusLayout", "UiSuite" },
        ["minimap"] = new[] { "AreaMap" },
        ["prompts"] = new[] { "PartyHud", "SkillBar", "UiSuite" },
    };

    /// <summary>A plugin made of parts that can be turned off (UI Suite) puts the ids of the pieces it replaces right now
    /// under this prefix + its internal name, as a string[]. Without it, an enabled replacer replaces all its pieces.</summary>
    public const string ReplacesPrefix = "HudEditor.Replaces:";

    /// <summary>Panel keys of plugins that were merged or renamed (UI Suite 1.0 took in Skill Bar, Chatbox Replacer,
    /// Status Effects Layout and Title Screen Black Bars; the menu that was UI Suite 0.3 is now UI Menu). Checked in this
    /// order: the first prefix that matches is moved.</summary>
    public static readonly (string From, string To)[] RenamedPanels =
    {
        ("UiSuite/Menu Button", "UiMenu/Menu Button"),
        ("UiSuite/Menu", "UiMenu/Menu"),
        ("UiSuite/Sub-menu", "UiMenu/Sub-menu"),
        ("SkillBar/", "UiSuite/"),
        ("ChatboxReplacer/", "UiSuite/"),
        ("StatusLayout/", "UiSuite/"),
        ("TitleBars/", "UiSuite/"),
    };

    private static HudClipRule Exact(int l, int t, int r, int b) => HudClipRule.Exact(new HudRect(l, t, r, b));

    // Chat: tab rows, the channel button, the choice buttons and the two message area layouts.
    private static readonly HudClipRule[] ChatRules =
    {
        new(8, 1031, 2200, 2200, 9, 1032, 2280, 2280),
        new(8, 1031, 2280, 2280, 9, 1032, 2368, 2368),
        new(8, 151, 2824, 2824, 9, 1032, 2904, 2904),
        Exact(0, 2560, 152, 2656),
        Exact(0, 2640, 152, 2744),
        Exact(0, 2728, 152, 2832),
        Exact(8, 2280, 1032, 2816),
        Exact(8, 2376, 1032, 2904),
    };

    public static readonly Piece[] All =
    {
        new("status", "Party status", new HudRect(0, 1608, 1696, 3584), new[] { Exact(0, 1608, 1696, 3584) }, false),
        new("prompts", "Prompts", new HudRect(2248, 1432, 4096, 3584), new[] { Exact(2248, 1432, 4096, 3584) }, false),
        new("minimap", "Minimap", new HudRect(3472, 152, 4056, 1104),
            new[] { Exact(3472, 152, 4056, 1056), Exact(3472, 200, 4056, 1104), Exact(2248, 0, 4096, 2152) }, false),
        // Last, so it wins mouse input where it overlaps party status.
        new("chat", "Chat", new HudRect(0, 2192, 1040, 2912), ChatRules, true),
    };
}
