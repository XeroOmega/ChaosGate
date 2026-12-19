using System.Collections.Concurrent;

namespace ChaosGate;

// A third-party plugin whose name an official list later takes is held, and replaced only when the player asks.
// Settings and folder moves run on workers; every step is picked up on the render thread in TickReplace.
internal static partial class PluginManager
{
    // Moved is where the settings went; Shown names the official plugin for the toast.
    private sealed record ReplaceStep(string Name, string? Error, string? Moved = null, string? Shown = null);

    private static readonly HashSet<string> Replacing = new(StringComparer.OrdinalIgnoreCase);
    private static readonly ConcurrentQueue<ReplaceStep> SettingsMoved = new();
    private static readonly ConcurrentQueue<ReplaceStep> ThirdRemoved = new();
    private static readonly Dictionary<string, string> MovedTo = new(StringComparer.OrdinalIgnoreCase);

    public static bool IsReplacing(PluginEntry e) => Replacing.Contains(e.InternalName);

    // Every rescan. Uses cached official names too, so a conflict found once stays held while offline.
    private static void UpdateConflicts()
    {
        OfficialNameSets? official = null;
        var changed = false;
        foreach (var e in Entries.Values)
        {
            var conflict = false;
            if (e.Installed is { } m && !e.InstalledOfficial && ThirdOrigins.ContainsKey(m.InternalName))
            {
                official ??= OfficialNames();
                conflict = official.Taken(m.InternalName, m.Name.Length > 0 ? m.Name : m.InternalName) != null;
            }
            if (conflict == e.NameConflict)
                continue;
            e.NameConflict = conflict;
            changed = true;
            if (conflict)
                Host.Log($"{e.InternalName} {e.Installed!.Version}: an official plugin now uses this name, held");
        }
        if (changed)
            Invalidate();
    }

    private static bool StillConflicted(string name) =>
        Entries.TryGetValue(name, out var e) && e.Installed != null && e.NameConflict;

    // The entry itself when the official list has its internal name, else the official plugin whose name it looks like.
    private static PluginEntry? ConflictTarget(PluginEntry e)
    {
        if (e.Remote is { Verified: true })
            return e;
        var m = e.Installed!;
        var keys = new HashSet<string>(ThirdParty.Keys(m.InternalName).Concat(ThirdParty.Keys(m.Name)), StringComparer.Ordinal);
        return Entries.Values
            .Where(o => o != e && o.Remote is { Verified: true } r
                        && (ThirdParty.Keys(r.Manifest.InternalName).Any(keys.Contains) || ThirdParty.Keys(r.Manifest.Name).Any(keys.Contains)))
            .OrderBy(o => o.InternalName, StringComparer.OrdinalIgnoreCase)
            .FirstOrDefault();
    }

    private static string? ReplaceRefusal(PluginEntry e, out PluginEntry? target)
    {
        target = null;
        if (!OfficialNamesKnown)
            return "the official plugin list is not loaded yet";
        target = ConflictTarget(e);
        if (target?.Remote is not { } r)
            return "the official plugin is not available right now";
        if (target != e && target.Busy)
            return "the official plugin is being installed";
        if (!Offerable(target, r.Manifest))
            return $"version {r.Manifest.Version} {NotOffered(target, r.Manifest)}";
        if (target != e && target.Installed != null && !target.InstalledOfficial)
            return "another copy of the official plugin is installed";
        return null;
    }

    /// <summary>Render thread. Moves the plugin's settings aside, then installs the official plugin over it.</summary>
    public static void ReplaceWithOfficial(PluginEntry e)
    {
        if (e.Installed is not { } m || !e.NameConflict || e.Busy || Replacing.Contains(m.InternalName))
            return;
        if (ReplaceRefusal(e, out _) is { } why)
        {
            NotReplaced(e, why);
            return;
        }
        var name = m.InternalName;
        Replacing.Add(name);
        e.InstallError = null;
        Host.Log($"{name} {m.Version}: replacing with the official plugin");
        SettingsCleanup.MoveAside(name, (error, moved) => SettingsMoved.Enqueue(new ReplaceStep(name, error, moved)));
    }

    private static void NotReplaced(PluginEntry e, string why)
    {
        e.InstallError = "Not replaced: " + why + ".";
        Host.Log($"{e.InternalName}: not replaced: {why}");
        Notifications.Add("Plugin not replaced", $"{e.Display.Name}: {Sentence(char.ToUpperInvariant(why[0]) + why[1..])}", NotifyKind.Error);
    }

    // Ends a replace that did not finish; the settings go back if their old name is still free.
    private static void ReplaceFailed(string name, PluginEntry? e, string why, bool toast, bool keepError = false)
    {
        Replacing.Remove(name);
        if (MovedTo.Remove(name, out var moved))
            SettingsCleanup.MoveBack(name, moved);
        if (e == null)
            Host.Log($"{name}: not replaced: {why}");
        else if (toast)
            NotReplaced(e, why);
        else if (!keepError || e.InstallError == null)
        {
            e.InstallError = "Not replaced: " + why + ".";
            Host.Log($"{name}: not replaced: {why}");
        }
    }

    // Render thread, every frame.
    private static void TickReplace()
    {
        while (SettingsMoved.TryDequeue(out var s))
            AfterSettingsMoved(s);
        while (ThirdRemoved.TryDequeue(out var s))
            AfterThirdRemoved(s);
    }

    private static void AfterSettingsMoved(ReplaceStep s)
    {
        if (s.Moved != null)
            MovedTo[s.Name] = s.Moved;
        Entries.TryGetValue(s.Name, out var e);
        if (e?.Installed == null || !e.NameConflict)
        {
            ReplaceFailed(s.Name, e, "it is no longer in conflict", toast: true);
            return;
        }
        PluginEntry? target = null;
        var why = s.Error ?? ReplaceRefusal(e, out target);
        if (why != null)
        {
            ReplaceFailed(s.Name, e, why, toast: true);
            return;
        }
        var r = target!.Remote!;
        if (target != e && target.InstalledOfficial)
        {
            RemoveThird(e, $"{target.Installed!.Name} {target.Installed.Version}");
            return;
        }
        if (r.Testing && !OptedIn(target.InternalName))
        {
            State.TestingPlugins.Add(target.InternalName);
            SaveState();
        }
        Download(target, r.Entry, target != e && IsEnabled(e), null, replaces: s.Name);
    }

    // From the replace download's install, or its failure; cur is the entry the official copy went to.
    private static void Replaced(string name, PluginEntry? cur, bool ok, string? shown = null)
    {
        Entries.TryGetValue(name, out var e);
        if (!ok)
        {
            ReplaceFailed(name, e, "the official plugin was not installed", toast: false, keepError: cur == e);
            return;
        }
        if (e != null && cur != e && e.Installed != null)
        {
            RemoveThird(e, shown);
            return;
        }
        Replacing.Remove(name);
        MovedTo.Remove(name);
        if (shown != null)
            ReplacedToast(name, shown);
    }

    private static void ReplacedToast(string name, string shown) =>
        Notifications.AddGrouped("replaced", "Plugin replaced", "{0} plugins replaced", shown, kind: NotifyKind.Success, key: name);

    // The third-party folder is renamed to install staging first, so a failed delete is finished at the next start.
    private static void RemoveThird(PluginEntry e, string? shown)
    {
        var name = e.InternalName;
        if (e.Installed is not { } m || !e.NameConflict || e.InstalledOfficial || !ThirdOrigins.ContainsKey(name))
        {
            ReplaceFailed(name, e, "the plugin changed during the replace", toast: true);
            return;
        }
        var dir = m.Directory;
        var root = InstalledRoot;
        CancelCopy(name);
        e.SettingsOpen = false;
        Unload(e);
        var record = PluginSignature.ValidName(name) ? Path.Combine(ThirdOriginsDir, name + ".json") : null;
        var gone = $"{dir}.{NewTag()}.new";
        Task.Run(() =>
        {
            string? error = null;
            try
            {
                // A tagged old copy left behind would be restored at the next start.
                foreach (var stale in PluginFiles.TaggedOld(root, name))
                    if (PluginFiles.Delete(stale) is { } why)
                        error ??= "an old copy could not be deleted: " + why;
                if (error == null)
                    Directory.Move(dir, gone);
            }
            catch (Exception ex)
            {
                error = ex.Message;
            }
            if (error == null)
            {
                if (PluginFiles.Delete(gone) is { } why)
                    Host.Log($"{name}: folder left in {gone}, deleted at the next start: {why}");
                try
                {
                    if (record != null)
                        File.Delete(record);
                }
                catch (Exception ex)
                {
                    Host.Log($"{name}: third-party record not deleted: {ex.Message}");
                }
            }
            ThirdRemoved.Enqueue(new ReplaceStep(name, error, Shown: shown));
        });
    }

    private static void AfterThirdRemoved(ReplaceStep s)
    {
        Entries.TryGetValue(s.Name, out var e);
        if (s.Error != null)
        {
            Host.Log($"{s.Name}: third-party copy not removed: {s.Error}");
            ReplaceFailed(s.Name, null, "its folder was not removed", toast: false);
            if (e != null)
                e.InstallError = "Not removed: " + s.Error;
            Notifications.Add("Plugin not removed", $"{e?.Display.Name ?? s.Name}: {s.Error}", NotifyKind.Error);
            return;
        }
        Replacing.Remove(s.Name);
        MovedTo.Remove(s.Name);
        Host.Log($"{s.Name}: third-party copy removed");
        ThirdOrigins.Remove(s.Name);
        State.Enabled.RemoveAll(n => n.Equals(s.Name, StringComparison.OrdinalIgnoreCase));
        EnabledChanged();
        State.TextureSwap.RemoveAll(n => n.Equals(s.Name, StringComparison.OrdinalIgnoreCase));
        State.TextureKeys.Remove(s.Name);
        State.Ultrawide.RemoveAll(n => n.Equals(s.Name, StringComparison.OrdinalIgnoreCase));
        State.SmoothFields.RemoveAll(n => n.Equals(s.Name, StringComparison.OrdinalIgnoreCase));
        SaveState();
        if (e != null)
            e.InstallError = null;
        Rescan();
        if (s.Shown != null)
            ReplacedToast(s.Name, s.Shown);
    }
}
