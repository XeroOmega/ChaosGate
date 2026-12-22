namespace ChaosGate;

public sealed partial class PluginContext
{
    /// <summary>Asks for Smooth Fields from the next game start, or withdraws the request (API level 24): the game's
    /// small copies of the frame (the blurred distance in fields) read the frame averaged over each copy texel. Vulkan
    /// only. Disabling, updating or uninstalling withdraws it. Render thread only. True when it will be on.</summary>
    public bool RequestSmoothFields(bool wanted) => PluginManager.RequestSmoothFields(Manifest.InternalName, wanted);
}

internal static partial class PluginManager
{
    // What the overlay read from overlay.ini at this game start, and what the next start will read.
    private static bool _sfNow, _sfNext, _sfKnown;
    private static string? _sfError;
    private static readonly HashSet<string> SfAsked = new(StringComparer.OrdinalIgnoreCase);

    public const string SmoothFieldsOnText = "Restart the game to turn Smooth Fields on.";
    public const string SmoothFieldsOffText = "Restart the game to turn Smooth Fields off.";

    // Render thread, first frame: the overlay has already read overlay.ini for this start.
    private static void ReadSmoothFieldsNow()
    {
        try { _sfNow = OverlayIni.SmoothFields(OverlayIniPath); }
        catch (Exception ex) { Host.Log("smooth fields setting not read: " + ex.Message); }
    }

    // The request is stored in plugins.json and counts only while the plugin is installed, enabled and not stopped.
    public static bool RequestSmoothFields(string name, bool wanted)
    {
        if (!OnRenderThread(name))
            return false;
        if (wanted)
            SfAsked.Add(name);
        var had = State.SmoothFields.Contains(name, StringComparer.OrdinalIgnoreCase);
        if (wanted == had && _sfKnown && _sfError == null)
            return _sfNext;
        if (wanted != had)
        {
            State.SmoothFields.RemoveAll(n => n.Equals(name, StringComparison.OrdinalIgnoreCase));
            if (wanted)
                State.SmoothFields.Add(name);
            SaveState();
        }
        return SyncSmoothFields();
    }

    public static unsafe string? SmoothFieldsRestart(PluginEntry e)
    {
        if (Native.Api != null && Native.Api->SmoothFieldsSet != null) return null;
        if (e.Installed == null || _sfNext == _sfNow)
            return null;
        var requested = State.SmoothFields.Contains(e.InternalName, StringComparer.OrdinalIgnoreCase);
        if (_sfNext)
            return e.Loaded && requested ? SmoothFieldsOnText : null;
        return SfAsked.Contains(e.InternalName) || requested ? SmoothFieldsOffText : null;
    }

    // Brings overlay.ini [smoothfields] enabled in line with the requests; returns whether it will be on at the next start.
    public static unsafe bool SyncSmoothFields()
    {
        var wanted = State.SmoothFields.Any(CountsForUltrawide);
        try
        {
            if (Native.Api != null && Native.Api->SmoothFieldsSet != null) Native.Api->SmoothFieldsSet(wanted ? (byte)1 : (byte)0, 4, 1.0f);
            var changed = OverlayIni.SyncSmoothFields(OverlayIniPath, wanted);
            if (changed || (_sfKnown ? wanted != _sfNext : wanted))
                Host.Log($"smooth fields {(wanted ? "on" : "off")} from the next game start");
            if (wanted != _sfNext)
                StatusChanged();
            _sfNext = wanted;
            _sfKnown = true;
            _sfError = null;
            return wanted;
        }
        catch (Exception ex)
        {
            if (_sfError != ex.Message)
                Host.Log("smooth fields setting not saved: " + ex.Message);
            _sfError = ex.Message;
            return _sfKnown && _sfNext;
        }
    }
}

// overlay.ini [smoothfields] enabled belongs to ChaosGate: 1 while a plugin asks for it, absent otherwise.
internal static partial class OverlayIni
{
    public const string SmoothFieldsSection = "smoothfields";

    public static bool SmoothFields(string path) => GetPrivateProfileIntW(SmoothFieldsSection, "enabled", 0, path) == 1;

    // True when the file changed. Throws IOException when it cannot be written.
    public static unsafe bool SyncSmoothFields(string path, bool on)
    {
        var buffer = new char[16];
        var n = GetPrivateProfileStringW(SmoothFieldsSection, "enabled", "", buffer, (uint)buffer.Length, path);
        var current = new string(buffer, 0, (int)n);
        if (current == (on ? "1" : ""))
            return false;
        Write(path, SmoothFieldsSection, "enabled", on ? "1" : null);
        return true;
    }
}
