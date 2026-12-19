using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

namespace ChaosGate;

internal static unsafe class Host
{
    public static string HomeDir { get; private set; } = "";
    public static string AppDir { get; private set; } = "";
    public static string Version => typeof(Host).Assembly.GetName().Version is { } v ? v.ToString(v.Revision > 0 ? 4 : 3) : "?";
    public static string LogDir => Path.Combine(HomeDir, "logs");
    // Named by the overlay's Log: one file per game process.
    public static string LogPath => Path.Combine(LogDir, $"overlay-{Environment.ProcessId}.log");
    public static string ConfigDir(string internalName) => Path.Combine(HomeDir, "pluginConfigs", internalName);

    public static void Log(string text)
    {
        var z = Utf8.Z(text ?? "", stackalloc byte[Utf8.StackBytes], out var rented);
        fixed (byte* p = z) Native.Api->Log(p);
        Utf8.Return(rented);
    }

    // Runs on the overlay's host thread; plugin start begins in the first Draw.
    public static void Start()
    {
        HomeDir = new string(Native.Api->HomeDir());
        AppDir = Path.GetDirectoryName(Path.GetDirectoryName(typeof(Host).Assembly.Location)!)!;
        Log($"framework {Version} on .NET {Environment.Version}; plugins in {PluginManager.InstalledRoot}");
        AppDomain.CurrentDomain.UnhandledException += (_, a) =>
            LogUnhandled(a.ExceptionObject as Exception, a.IsTerminating ? "unhandled exception, the game will close" : "unhandled exception");
        TaskScheduler.UnobservedTaskException += (_, a) =>
        {
            a.SetObserved();
            LogUnhandled(a.Exception, "unobserved task exception");
        };
        Style.Settings = FrameworkSettings.Load();
    }

    private static void LogUnhandled(Exception? ex, string what)
    {
        try
        {
            var owner = PluginManager.OwnerOf(ex);
            Log(owner == null ? $"{what}: {ex}" : $"{owner}: {what} on a plugin thread: {ex}");
        }
        catch
        {
        }
    }

    private static readonly System.Diagnostics.Stopwatch Timer = new();
    private static bool _pluginsStarted;

    // A plugin that leaves the ImGui stack unbalanced is recovered every frame and logged once per load.
    private static void StackWarning(PluginEntry e, string where)
    {
        if (e.StackWarned)
            return;
        e.StackWarned = true;
        Log($"{e.InternalName}: {where} left the ImGui stack unbalanced; recovered");
    }

    public static void Draw()
    {
        Style.FollowDisplay(Ui.DisplaySize.Y);
        Style.ApplyIfDirty();
        ChaosGate.Draw.Fade = 1f;
        MenuFade.NewFrame();
        Ui.ResetDisabled();
        Ui.ResetWindows(0);
        PluginManager.FinishRetired();
        PluginManager.PollUltrawide();
        if (!_pluginsStarted)
        {
            _pluginsStarted = true;
            try { PluginManager.Start(); }
            catch (Exception ex) { Log("plugin manager start failed: " + ex); }
        }
        var firstDraw = false;
        // The client's F12 hides its own UI; plugin windows follow while ChaosGate's menu is closed. Draw still runs.
        var hidden = Native.Api->ClientUiHidden() != 0 && Native.Api->MenuOpen() == 0;
        foreach (var e in PluginManager.Active)
        {
            if (e.Session?.Fault is { } messageFault)
            {
                PluginManager.Fault(e, messageFault);
                continue;
            }
            Native.Api->UiCheckpoint();
            fixed (byte* owner = HudLayout.OwnerKey(e.InternalName))
                Native.Api->UiPanelsBegin(owner);
            Exception? error = null;
            var bytes = Perf.Bytes;
            firstDraw |= e.TimeFirstDraw;
            var jit = e.TimeFirstDraw ? Perf.Jit : default;
            try
            {
                Timer.Restart();
                e.PluginContext?.RaiseUpdate();
                if (hidden)
                    Native.Api->UiSuppress(1);
                e.Instance?.Draw();
                e.DrawMs = e.DrawMs * 0.95 + Timer.Elapsed.TotalMilliseconds * 0.05;
                Perf.AddDraw(e, Timer.ElapsedTicks, Perf.Bytes - bytes);
                if (e.TimeFirstDraw)
                    Perf.FirstDraw(e, Timer.ElapsedTicks, jit);
            }
            catch (Exception ex)
            {
                error = ex;
            }
            if (hidden)
                Native.Api->UiSuppress(0);
            var unbalanced = Native.Api->UiRecover() != 0;
            Native.Api->UiPanelsEnd();
            Ui.ResetDisabled();
            Ui.ResetWindows(0);
            if (error != null)
                PluginManager.Fault(e, error);
            else if (unbalanced)
                StackWarning(e, "Draw");
            if (!e.RestartToasted && e.RestartText is { } restart)
            {
                e.RestartToasted = true;
                Notifications.Add("Restart the game", $"{e.Display.Name}: {restart}", NotifyKind.Warning);
            }
        }
        PostFilter.Apply();
        // After the draws, so a plugin's Initialize and its first Draw fall in different frames.
        if (!PluginManager.Started)
        {
            try { PluginManager.FinishStart(load: !firstDraw); }
            catch (Exception ex) { Log("plugin manager start failed: " + ex); }
        }
        Perf.LogFirstDraws();
        foreach (var e in PluginManager.Active)
        {
            if (hidden || !e.SettingsOpen || e.Instance is not { HasSettings: true })
                continue;
            Exception? error = null;
            // Height follows the content, so settings a plugin adds later never sit below the edge.
            if (e.SettingsWidth > 0)
                Ui.SetNextWindowSize(new System.Numerics.Vector2(e.SettingsWidth, 0), Cond.Always);
            else
                Ui.SetNextWindowSize(new System.Numerics.Vector2(420 * Ui.Scale, 0), Cond.FirstUseEver);
            Ui.SetNextWindowSizeConstraints(new(160 * Ui.Scale, 0), new(float.MaxValue, Ui.DisplaySize.Y * 0.9f));
            Ui.PushFont(Font.Body, 15f);
            var fade = MenuFade.Alpha;
            if (fade < 1f)
                Ui.PushStyleVar(StyleVar.Alpha, fade);
            ChaosGate.Draw.Fade = fade;
            var shown = Ui.BeginOwn($"{e.Display.Name} settings###settings-{e.InternalName}", ref e.SettingsOpen);
            Native.Api->UiCheckpoint();
            Ui.ResetWindows(1, 1);
            if (shown)
            {
                e.SettingsWidth = Ui.WindowSize.X;
                if (e.RestartText is { } restart)
                {
                    Ui.PushStyleColor(StyleColor.Text, Theme.Current.Warn);
                    Ui.TextWrapped(restart);
                    Ui.PopStyleColor();
                    Ui.Spacing();
                }
                try { e.Instance.DrawSettings(); }
                catch (Exception ex) { error = ex; }
            }
            var unbalanced = Native.Api->UiRecover() != 0;
            Ui.ResetDisabled();
            Ui.ResetWindows(1);
            Ui.End();
            ChaosGate.Draw.Fade = 1f;
            if (fade < 1f)
                Ui.PopStyleVar();
            Ui.PopFont();
            if (error != null)
                PluginManager.Fault(e, error);
            else if (unbalanced)
                StackWarning(e, "DrawSettings");
        }
        Native.Api->UiCheckpoint();
        var t = Perf.Now;
        try
        {
            if (Native.Api->MenuOpen() != 0)
            {
                // The menu reads entries the start worker is still filling.
                if (PluginManager.Ready)
                {
                    Installer.Draw();
                    Perf.Menu.Add(Perf.Now - t);
                }
            }
            else
                Installer.MenuClosed();
        }
        catch (Exception ex)
        {
            Log("installer: " + ex);
        }
        ChaosGate.Draw.Fade = 1f;
        Ui.Zoom = 1f;
        if (Native.Api->UiRecover() != 0)
            Log("installer: unbalanced ImGui stack recovered");
        t = Perf.Now;
        try
        {
            if (Style.Settings.Notifications && !hidden)
                Notifications.Draw();
        }
        catch (Exception ex)
        {
            Log("notifications: " + ex.Message);
        }
        Perf.Toasts.Add(Perf.Now - t);
        Installer.SaveIfDue();
        if (PluginManager.Started)
        {
            t = Perf.Now;
            PluginManager.Tick();
            Perf.Tick.Add(Perf.Now - t);
            t = Perf.Now;
            PluginManager.SaveErrorsIfChanged();
            Perf.Errors.Add(Perf.Now - t);
        }
        GameMemory.Maintain();
    }

    private const int MaxMessageFaults = 3;

    public static bool WindowMessage(nint hwnd, uint msg, ulong wparam, long lparam, out long result)
    {
        result = 0;
        if (Installer.CapturingKey && (msg == 0x0100 || msg == 0x0104))
        {
            // Modifiers, Caps Lock, Win, Tab, Enter, Space and F4 (Alt+F4) are never toggle keys.
            if (wparam is 0x09 or 0x0D or 0x10 or 0x11 or 0x12 or 0x14 or 0x20 or 0x5B or 0x5C or 0x73 or (>= 0xA0 and <= 0xA5))
                return true;
            Installer.CapturingKey = false;
            if (wparam != 0x1B)
                Native.Api->SetToggleKey((uint)wparam);
            return true;
        }
        // From an overlay window outside the game: key capture only.
        if (hwnd == 0)
            return false;
        var active = PluginManager.Active;
        if (active.Length == 0)
            return false;
        var m = new WindowMessage();
        m.Hwnd = hwnd;
        m.Msg = msg;
        m.WParam = wparam;
        m.LParam = lparam;
        m.Handled = false;
        m.Result = 0;
        foreach (var e in active)
        {
            // Counted, never locked: a handler may re-enter the window procedure, which takes the ImGui lock.
            var s = e.Session;
            if (s == null || s.Fault != null || !s.TryEnter())
                continue;
            try
            {
                s.Context.RaiseWindowMessage(m);
            }
            catch (Exception ex)
            {
                var n = Interlocked.Increment(ref s.Faults);
                if (n == 1)
                    Log($"{e.InternalName}: WindowMessage threw: {ex}");
                if (n >= MaxMessageFaults)
                    s.Fault = ex;
            }
            finally
            {
                s.Exit();
            }
            if (m.Handled)
            {
                result = m.Result;
                return true;
            }
        }
        return false;
    }
}

public static unsafe class Entry
{
    [UnmanagedCallersOnly]
    public static int Initialize(nint api, nint managed)
    {
        try
        {
            var a = (NativeApi*)api;
            if (a->Version != Native.ApiVersion || a->Size != (uint)sizeof(NativeApi))
                return 2;
            Native.Api = a;
            Host.Start();
            var m = (ManagedApi*)managed;
            m->Draw = &Draw;
            m->WindowMessage = &WindowMessage;
            return 0;
        }
        catch (Exception ex)
        {
            try { Host.Log("framework start failed: " + ex); } catch { }
            return 1;
        }
    }

    [UnmanagedCallersOnly]
    private static void Draw()
    {
        var start = Perf.Now;
        var bytes = Perf.Bytes;
        try
        {
            Host.Draw();
            Perf.EndFrame(start, bytes);
        }
        catch (Exception ex) { Host.Log("draw failed: " + ex); }
    }

    [UnmanagedCallersOnly]
    private static byte WindowMessage(nint hwnd, uint msg, ulong wparam, long lparam, long* result)
    {
        try
        {
            if (Host.WindowMessage(hwnd, msg, wparam, lparam, out var r))
            {
                *result = r;
                return 1;
            }
        }
        catch (Exception ex)
        {
            Host.Log("window message failed: " + ex.Message);
        }
        return 0;
    }
}
