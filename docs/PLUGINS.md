# Writing a ChaosGate plugin

A plugin is a .NET 8 class library that ChaosGate loads into the game. It draws with Dear ImGui and can read window messages, show notifications and save settings. `examples/ExamplePlugin` is a complete plugin to copy from.

## Rules

Plugins run on a shared server. They must follow the .hack//Epitaph server rules:

- No automation: nothing that plays for the player.
- No hidden game information: no RNG, drop tables, enemy stats or anything else the game does not show.
- Nothing that replaces a game mechanic or an item players earn or buy, such as a map reveal.
- Never read, store or send the player's login or the server address.

ChaosGate never changes game files, and plugins should not either.

## Quick start

1. Clone the repo with `--recursive` and install the .NET 8 SDK.
2. Copy `examples/ExamplePlugin` to a new folder next to it, for example `examples/MyPlugin`.
3. Rename the `.csproj`, the namespace, and `InternalName`, `Name` and `Assembly` in `plugin.json`.
4. Build and copy it into ChaosGate in one step:

   ```
   dotnet build -c Release -p:ChaosGateData=<ChaosGate>\data
   ```

   `<ChaosGate>\data` is the `data` folder next to `ChaosGate.exe`, or `%LOCALAPPDATA%\ChaosGate` when that folder is not writable.
5. Start the game through ChaosGate, press Insert, and enable the plugin on the Installed page.

After that, every build reloads the plugin in the running game, unless hot reload is off in the plugin manager's Settings. A change to any file in the plugin's folder, subfolders included, counts as a build. Write files at runtime to `ConfigDirectory`, never to the plugin's own folder: a plugin whose folder changes again right after each load, or that reloads more than six times a minute, has its hot reload paused until it is switched off and on.

A plugin outside this repo can reference `framework\ChaosGate.Framework.dll` from a ChaosGate install instead of the project. Keep `Private="false"` so the framework is not copied next to the plugin.

## plugin.json

| Field | Meaning |
|---|---|
| `InternalName` | Unique id. Also the folder name and the settings folder name. |
| `Name` | Name shown in the plugin manager. |
| `Author`, `Description`, `Tags` | Shown in the plugin manager. |
| `Version` | `major.minor.patch`. A higher version in `plugins-available` or in the official list updates installed copies. |
| `Assembly` | The plugin's DLL file name. |
| `ApiLevel` | `1` for the standard API (ChaosGate 0.4.0 or later), `3` when the plugin uses `context.Memory` (0.6.0 or later), `5` when it uses `Game.SetDisplay`, `7` when it uses `GameTexture` (both 0.8.0 or later), `9` when it uses `Draw.Polygon` or `Draw.Polyline` (0.8.4 or later), `10` when it uses `TextureSwap` or `Png` (0.8.5 or later), `11` when it uses live texture swaps (`RequestTextureSwap(key, scale)`, `TextureSwap.Status`; 0.8.6 or later), `12` when it uses `TextPages` (0.8.7 or later), `13` when it reads `Colors.Background` (0.8.18 or later), `14` when it uses `GameMemory.CompareExchange` (0.8.25 or later), `15` when it uses `StreamedTexturePack` (0.8.31 or later), `16` when it uses `Memory.RootCapture` or `Memory.ArmRoot(slot, address, out why)` (0.8.32 or later), `17` when it uses `Game.Crt` or `PostFilter`, `18` when it uses `Memory.WriteCodeCave`, `19` when it uses `PostFilterKind.Preset` or `PostFilterSettings.FilterPluginWindows`, `20` when it uses `StreamedArtFormat` or `StreamedTexturePack.OpenCount` (all 0.8.33 or later), `21` when it uses `RestartNeeded` (0.8.34 or later), `22` when it uses `RequestUltrawide` (0.8.36 or later), `23` when it uses `HudLayout`, `24` when it uses `RequestSmoothFields` (both 0.8.37 or later). A ChaosGate that does not offer the level keeps the installed version and says the plugin needs a newer ChaosGate. |
| `Changelog` | Shown in the plugin manager. `\n` starts a new line. |
| `Clients` | Optional. Game client versions the plugin was made for, as the client exe reports them (`"v0.1.720a"`), or the exe's SHA-256. On any other client an official copy waits for an update instead of loading; a local copy still loads and its card says it was made for another game version. |

An optional `icon.png` in the plugin folder is shown on its card (at most 512 KB, drawn at 22 pixels).

## Lifecycle and threads

The plugin class implements `IChaosPlugin`:

| Member | Called | Thread |
|---|---|---|
| `Initialize(PluginContext)` | once after loading | render |
| `Draw()` | every frame, inside the ImGui frame | render |
| `HasSettings`, `DrawSettings()` | while its settings window is open | render |
| `Dispose()` | on disable, uninstall, update and hot reload | render |
| `context.Update` event | every frame, before `Draw` | render |
| `context.WindowMessage` event | every window message, before the game sees it | window |

- Unsubscribe from every event in `Dispose`. A plugin is unloaded and loaded again on every hot reload.
- `Dispose` is not called when the game closes. Save settings soon after they change.
- Do little in `WindowMessage`. Set a flag there and act on it in `Update`.
- Long work such as file or network access belongs on a background task. Stop that task in `Dispose`.
- An exception in `Draw`, `DrawSettings` or `Update` stops the plugin and is written to the log. Three exceptions from `WindowMessage` in one session stop the whole plugin too. A stopped plugin stays switched on, and its card offers Retry and Turn off.
- If a `WindowMessage` handler is still running when the plugin is unloaded, `Dispose` runs on a later frame. No handler starts after the unload.
- Catch exceptions on your own threads and tasks. They are logged, but an uncaught exception on a thread closes the game.
- ImGui calls left open (a `Begin` without `End`, a `Push` without `Pop`) are closed after each call and logged once.
- While the game's UI is hidden with F12 and the ChaosGate menu is closed, `Draw` still runs but nothing it draws is shown, and settings windows are not drawn.

## API

`PluginContext`:

- `Manifest`: the plugin's `plugin.json`.
- `Log.Info(...)`, `Log.Error(...)`: written to `data\logs\overlay-<pid>.log`.
- `LoadConfig<T>()`, `SaveConfig<T>(config)`: `data\pluginConfigs\<InternalName>\config.json`. Only public properties are saved. `Vector2` and `Vector4` have none, so store numbers or `float[]`. Saving writes a file, so wait until a value stops changing instead of saving every frame.
- `ConfigDirectory`: the plugin's own folder for other files.
- `Update` event: every frame on the render thread, before `Draw`.
- `WindowMessage` event: every window message on the window thread, before the game sees it. Set `Handled = true` (and `Result`) to keep it from the game.
- `Notify(title, text, kind)`: a corner notification. Safe from any thread.
- `RestartNeeded(reason)`: tells the player a change shows only after restarting the game (API level 21). The plugin's card shows RESTART with the reason, its settings window shows the reason at the top, and a toast appears once per session. Pass null to clear it. Safe from any thread. A plugin that asked for texture swaps while they were off this session gets the same alert without calling it.
- `Game.WindowHandle`, `Game.IsFocused`, `Game.Time` (seconds), `Game.ClientVersion`.
- `Game.TextInputOpen`: chat or the login box has the keyboard. Ignore hotkeys while it is true.
- `Game.OverlayMenuOpen`: the plugin manager is open.
- `Memory` (API level 3): memory access with signature scanning. Signatures can break on any client update.
- `Memory.CompareExchange(addr, value, expected, out observed)` (API level 14): an interlocked write of one aligned 32-bit value in the game's heap. It stores `value` only when the field holds `expected`; `observed` is what it found, so the write happened when `observed == expected`. It returns false for an unaligned address, an address inside the game exe or any loaded module, memory that is not committed private read-write, or a fault. Use it for display state only, never for gameplay.
- `Memory.ArmRoot(slot, address, out why)` (API level 16): the same root watch as `ArmRoot(slot, address)`, plus the reason when it returns null. Where the system's debug registers do not work (ARM hosts and macOS), roots are caught by a one-byte trap at the function's entry instead; that needs a function start in the game exe. Stop retrying when `why.IsPermanent()` is true. `Memory.RootCapture` says which way roots are caught.
- `Memory.WriteCodeCave(name, capacity, build)` (API level 18): executable memory within 2 GB of the game exe, for code that a 5-byte `jmp` written with `Memory.PatchCode` reaches. `build` gets the block's address and returns up to `capacity` bytes (at most 4096); it can be called twice. A block is written once and never freed, since a game thread may still be inside it after its jump is removed. Loading the plugin again with the same name and bytes gets the same block back. Write the cave first, then patch the jump; dispose the jump patch to turn it off. Patches a plugin leaves are restored when it unloads, the last applied first. Use it for display changes only, never for gameplay.
- `Game.Crt` (API level 17): the game's CRT filter as its Options menu set it: `Kind` (off, Basic scanlines, Royale, Lottes Fast), `ScanlineThickness`, `Gain`, `Saturation`, `Aspect`, `Resolution`, `ImageFilter` (the game's image_filter value as stored; `Fxaa` is true for 3), the picture rect (`PicturePos`, `PictureSize`) and the shader `Controls`. `Available` is false until the game's renderer exists, or when ChaosGate does not recognise the client build. Read only.
- `PostFilter` (API level 17): a filter over the game's frame, drawn inside the game's picture under the plugin windows, so they stay sharp. With API level 19, `FilterPluginWindows = true` draws it after them instead, over the windows too; ChaosGate's own windows (menu, settings, toasts) stay sharp over it, except while a plugin's modal popup is open. `PostFilter.Set(new PostFilterSettings { Kind = PostFilterKind.Scanlines })` picks the game's Basic scanlines or CRT Lottes Fast (`PostFilterKind.LottesFast`) with their settings; `Kind = Off` or `PostFilter.Clear()` turns it off. One plugin owns it at a time: the first to set it keeps it until it turns it off or unloads, and `Set` returns false for the others. It waits while the game's own CRT filter is on, and stays off when the game's CRT setting cannot be read (`GameSettingUnknown`); `PostFilter.Status` says what it does now (`GameFilterOn`, `OtherPlugin`, ...). Set it when a setting changes, not every frame. With API level 19, `Kind = PostFilterKind.Preset` runs a RetroArch `.slangp` preset (`PresetPath`) through librashader, on Vulkan and DX12: `PresetParameters` overrides the preset's parameters without a recompile, `Resolution` is the input grid as for Lottes, and `Area = PostFilterArea.Window` draws over the whole window for presets with a bezel. The preset compiles off the render thread; `Status` is `Preparing` meanwhile and `Failed` with `PostFilter.Message` saying why when it does not load. Mega Bezel is very demanding: it can drop the frame rate a lot, on weaker PCs it can crash the game, and loading it takes several seconds. The launcher ships no librashader or shaders; the Crt plugin carries its own, so a preset plugin sets `LibraryFolder` to a folder with librashader.dll (dxcompiler.dll loads only from beside it).
- `HudLayout` (API level 23): moves, scales and hides parts of the game's HUD and of other plugins' windows. The client draws its HUD into a 4096x3584 space and clips each part (chat, minimap, party status, prompts) with its own scissor rect; `HudLayout.Set(groups)` takes `HudGroup`s, each a set of `HudClipRule`s that match those rects, its `Bounds`, an offset in HUD units, a `Scale` (0.25 to 4, around the bounds' top-left), `Hidden` and `Interactive` (mouse input inside the moved bounds goes to where the game still has the part). The overlay moves the viewport and scissor while a group's rect is set, so the game's memory is not changed. `DrawnGroups` says which groups were drawn in the last half second and `RecentClips()` lists the HUD rects drawn in the last second, for finding new parts. `SetPanels(moves)` moves, scales or hides another plugin's window (`"<InternalName>/<window name>"`) or what it draws outside its windows (`"<InternalName>/#overlay"`); `DrawnPanels()` lists them with where their plugin drew them. Only the picture of a panel moves; its clicks stay where the plugin put it. One plugin owns the layout at a time, until `Clear()` or unload. With Fragment Ultrawide on, groups move from where it puts them; `UltrawideActive`, `ScreenArea` and `StockRect(i)` say where that is. `DrawnPanels()` gives the bounds of what each window drew (with what its plugin drew with `foreground: true` between its `Begin` and `End`) and the `Anchor` a move scales around. HUD layout is off with `[hudlayout] enabled=0` in `overlay.ini`.
- `Game.SetDisplay(command)` (API level 5): changes a display setting live through the game's own console handler. Only these are accepted: `hdr on|off`, `exposure 0.5-2`, `ssao 0-1`, `shadow_distance 0-24000`, `distant_lod on|off`, `presentation_filter linear|nearest`, `deflicker on|off`. `Game.DisplayState` shows whether it is ready.
- `GameTexture` (API level 7): `GameTexture.Create(width, height, rgba)` uploads 8-bit RGBA pixels (sRGB, straight alpha, up to 2048x2048) and `Draw.Image(texture, min, max, uv0, uv1, tint)` draws them. Create, `Update` and `Dispose` work from any thread; the image shows from the next frame. Textures a plugin does not dispose are freed when it unloads.
- `TextureSwap` (API level 10): replaces one of the game's textures with plugin art when the game uploads it. `TextureSwap.RegisterPng(TextureKey.Parse("256x256 exact 31436ad0f1f1e4e3"), path)` takes the size and hash the overlay log prints with `[texswap] log=1`. The art shows from the texture's next upload. From API level 11, `Register`, `Enabled` and `Dispose` apply at the next frame for a texture the overlay already holds (one a registered swap or a key request matched at its upload); others are found on the GPU within a few frames, on Vulkan and DX12, when a plugin that asks with `RequestTextureSwap` was installed at game start; they show at the texture's size until the next game start, when HD art can be sharp. `Status` tells what shows now. Art can be 2 to 8 times the texture's size; a texture not held for HD at game start shows it at its own size until the next start. Swaps a plugin leaves are removed when it unloads. Swaps must be on when the game starts; otherwise `Register` returns null. `Png.Decode` reads 8-bit PNGs into RGBA.
- Texture swaps are on at every game start from ChaosGate 0.8.12, unless the player sets `enabled=0` under `[texswap]` in `overlay.ini`. `RequestTextureSwap(true)` (API level 10) also turns them back on from the next game start in that case, and `false` withdraws the request; disabling, updating or uninstalling the plugin withdraws it, so ask again in `Initialize`. Call it on the render thread. It returns whether swaps will be on at the next start.
- `RequestSmoothFields(true)` (API level 24) turns Smooth Fields on from the next game start, and `false` withdraws the request. On Vulkan the overlay then replaces the game's GS fragment shader with one that reads the game's small copies of the frame (the blurred distance in fields) averaged over each copy texel instead of at one spot, so they stop shimmering around near objects; with Fragment Ultrawide on, the replacement carries Ultrawide's scene remap. It stays on while at least one installed, enabled plugin asks for it, like `RequestUltrawide`; ask again in `Initialize`, on the render thread. `[smoothfields] enabled` in `overlay.ini` belongs to ChaosGate.
- `RequestUltrawide(true)` (API level 22) turns ultrawide on from the next game start, and `false` withdraws the request. It stays on while at least one installed, enabled plugin asks for it; disabling, updating or uninstalling the plugin withdraws it, so ask again in `Initialize`. Call it on the render thread. It returns whether ultrawide will be on at the next start, and the plugin's card says when a restart is needed.
- `upload_memory` under `[texswap]` in `overlay.ini` picks the memory for the game's upload staging buffers while swaps or `log=1` are on. `auto` (default) moves them from uncached host-visible memory (such as Resizable BAR) to cached system memory under Wine only, where reading them for texture and text checks was slow; `cached` does that on any system, and `off` leaves the game's choice. The environment variable `CHAOSGATE_UPLOAD_MEMORY` with the same values overrides the file. The overlay log says what was chosen at game start (`texswap: upload memory: ...`).
- `RequestTextureSwap(key, scale)` (API level 11) has the overlay hold one texture from the next game start so later changes are live, and turns swaps on. Scale 2 to 8 also shows it through an HD image of the game's pixels, so HD art registered later is sharp at once; 1 holds it at its own size; 0 withdraws the key. The request stays while the plugin is installed, enabled or not, so turning the plugin off and on needs no restart. Ask again in `Initialize`.
- `TextPages` (API level 12) draws the game's text pages (menus, names, chat in the bitmap font) at 2 to 8 times their size. Set the font the pages are decoded with (`SetFont`: the 16-colour text palette and the glyph tables, read from the running game), an HD glyph set per scale (`SetGlyphs`), then `SetMode(Upscale or Glyphs, scale)`. `Upscale` shows the game's own pixels through the HD image and looks like the game. Mode and glyph changes reach pages already on screen; a new scale reaches pages drawn from then on. Needs swaps on at game start (the default; still call `RequestTextureSwap(true)`). One plugin owns it at a time; its settings are cleared when it unloads. `Stats` gives counts only.
- HD art for `TextureSwap`: art 2 to 8 times the texture's size on both sides (same layout scaled, at most 2048, e.g. 1024x1024 for a 256x256 atlas) is drawn from a larger GPU image of the overlay's own, so the game's UVs still land on the same cells. Pass it to `RegisterPng`, or to `Register(key, width, height, rgba)`. If the overlay cannot use it, the art shows at the texture's size and the log says why.

- `StreamedTexturePack` (API level 15) serves HD art for many textures from one file without holding it in memory. The file holds tightly packed straight-alpha RGBA8 images; each `StreamedTexture` gives an exact key with format 37, the byte offset of its art and the art's size, in the texture's aspect ratio. Textures with art over 8 times their size on a side are skipped. For example:

  ```csharp
  var key = TextureKey.Parse("256x256 exact 31436ad0f1f1e4e3") with { Format = 37 };
  var row = new StreamedTexture(key, byteOffset: 0, artWidth: 1024, artHeight: 1024);
  _pack = StreamedTexturePack.Register(Path.Combine(context.ConfigDirectory, "art.rgba"), [row], maxScale: 4);
  ```

  Art can also be stored as BC1 or BC3 blocks with the five-argument constructor, for example `new StreamedTexture(key, byteOffset, 1024, 1024, StreamedArtFormat.Bc1)` (API level 20). BC art has sides that are multiples of 4 and starts at a multiple of its block size (8 bytes for BC1, 16 for BC3); blocks run left to right, then top to bottom. It is decoded to RGBA8 on the pack's worker thread before it is scaled, so it takes less disk and read time but the same memory once loaded. BC1 blocks in 3-colour mode give transparent black. `StreamedTexturePack.OpenCount` (API level 20) is the number of packs open from all plugins; a fifth is refused.

  When the game uploads a matching texture it is shown through an HD image (`maxScale` times its size, 2 to 8, at most 2048 per side) holding the game's pixels; the art is read and scaled (colour bilinear, alpha nearest) off the game's threads and appears a frame or two later. Textures the game already shows switch to the pack art in place if they already have an HD copy; the others keep their look until the game creates them again. A cache of 64 MB keeps recent art; the game's own pixels of up to 128 MB of pack textures are kept to restore them. `Dispose`, or unloading the plugin, puts the game's pixels back. A `TextureSwap` for the same key wins over a pack, and the first pack opened wins over later ones. At most 4 packs, 20000 textures each, and files up to 32 GiB; keep the file unchanged while the pack is open. Like `TextureSwap`, packs need swaps on (the default; see `RequestTextureSwap(true)` above). `Register` returns null when the overlay refuses the pack, and the overlay log says why.

`IChaosPlugin.HasSettings`: return `true` to get a Settings button on the plugin's card. The button opens a window whose body is `DrawSettings()`.

`Ui` wraps Dear ImGui: windows, text, buttons, checkboxes, sliders, combos, colour pickers, tables, tabs, popups and tooltips. Buttons and checkboxes get the ChaosGate look. `Draw` draws `Line`, `Rect`, `RectFilled`, `Gradient`, `Triangle`, `Hexagon`, `Text`, `TextSpaced` (letter-spaced captions) and `Image` (a `GameTexture`). Pass `foreground: true` to draw over every plugin window; while a post filter covers plugin windows, ChaosGate's own windows stay over it.

- `Draw.Polygon(points, color)` (API level 9) fills a convex shape in one piece, in either winding. Use it for translucent shapes: two `Triangle` calls that share an edge show a faint line along it, because each edge is anti-aliased.
- `Draw.Polyline(points, color, thickness, closed)` (API level 9) draws a connected line through the points. `closed: true` joins the last point to the first.
- Both take a `ReadOnlySpan<Vector2>` of up to `Draw.MaxPolyPoints` (1024) points and allocate nothing; a `stackalloc` span works. Longer spans draw nothing. `Colors` gives the current ChaosGate theme colours, so a plugin matches the user's theme.

## Sharing a plugin

Put the plugin folder (DLL plus `plugin.json`) in `plugins-available` of a ChaosGate install, and install it from the All plugins page. Plugins from this folder show an UNVERIFIED badge unless their files match a signed official release. A plugin in its own files can use any license. See [LICENSE](../LICENSE).

To have a plugin signed into the official list, open a pull request on [dotChaosGate/plugins](https://github.com/dotChaosGate/plugins/blob/main/submissions/README.md) that names your repository and the commit to build.

## Hosting your own plugin repository

Players can add your plugin list under Settings, General, Sources, Third-party repositories. Your plugins then show a THIRD-PARTY badge and "Third-party: <host>" as their source. ChaosGate does not check them; you are responsible for what you publish.

The list is a JSON file at any `https://` address on the default port, in the same shape as the official `pluginmaster.json`, without signatures:

```json
{
  "Format": 1,
  "Plugins": [
    {
      "InternalName": "MyPlugin",
      "Name": "My Plugin",
      "Author": "you",
      "Version": "1.2.0",
      "ApiLevel": 16,
      "Description": "What it does.",
      "Changelog": "1.2.0: what changed.",
      "Tags": ["qol"],
      "DownloadUrl": "https://example.org/files/MyPlugin-1.2.0.zip",
      "Size": 48213,
      "Sha256": "<SHA-256 of the zip, 64 lowercase hex digits>"
    }
  ]
}
```

A repository on GitHub, step by step:

1. Build the plugin and zip the files of its output folder, with `plugin.json` at the top of the zip.
2. Make a release in your GitHub repository, for example with the tag `v1.2.0`, and attach the zip. Its address is then `https://github.com/name/plugins/releases/download/v1.2.0/MyPlugin-1.2.0.zip`.
3. Get the zip's size in bytes and its SHA-256: in PowerShell, `(Get-Item MyPlugin-1.2.0.zip).Length` and `(Get-FileHash MyPlugin-1.2.0.zip).Hash.ToLower()`. The hash must be lowercase.
4. Write `repo.json` as above with that address, size and hash, and commit it to the repository's `main` branch.
5. Give players its raw address, `https://raw.githubusercontent.com/name/plugins/main/repo.json`. They paste it into the box under Third-party repositories and press Add.

For an update, release the new zip, edit the entry's `Version`, `DownloadUrl`, `Size` and `Sha256`, and commit `repo.json` again. Players get the update announced the next time ChaosGate checks for updates.

- The zip holds the plugin folder's files, with `plugin.json` at the top. Its `InternalName`, `Version`, `Author`, `ApiLevel` and `Clients` must match the entry, and the `Assembly` must be in it.
- `Size` and `Sha256` must match the zip exactly, or nothing is installed. `TreeSha256` is optional; when given, the unpacked files must match it.
- The download must be `https://` too, on every redirect. The limits are the official ones: list 1 MB, zip 32 MB, 64 MB unpacked, 256 files, 200 entries per list.
- A name that is in the official list is refused, and so is a version the official list revokes. An internal or display name that looks like an official plugin's name is refused too.
- If the official list later takes or looks like the name of an installed plugin, that plugin stops and shows CONFLICT. It does not update. On a first start with no saved official list, the plugin loads and stops once the list arrives.
- The player can uninstall it, or press "Replace with the official plugin". Its settings folder is renamed to `<InternalName>.third-party`, or `.third-party-2`, `-3` and so on when that name is taken. If the official plugin has the same internal name, it is installed in its place. If only the names look alike, the official plugin is installed under its own name and the third-party plugin is removed. If the replace fails, the settings folder gets its old name back when that name is still free.
- A plugin updates only from the repository it was installed from. Updates are announced, never installed automatically. Removing a repository keeps its plugins installed, without updates.

## Official plugins

ChaosGate uses two repos. ChaosGate itself and `chaosgate-release.json` are released here, in [dotChaosGate/ChaosGate](https://github.com/dotChaosGate/ChaosGate). Official plugins come from the `plugins` release of [dotChaosGate/plugins](https://github.com/dotChaosGate/plugins): ChaosGate reads `pluginmaster.json` from it at startup and when you press Check for updates. Each entry is signed with the ChaosGate Ed25519 key; ChaosGate checks the signature, the zip's SHA-256 and every unpacked file before it installs anything. A plugin that fails a check is not installed, and its card says why. Official plugins carry no badge; only plugins that are not verified show UNVERIFIED.

Updates from GitHub are announced, not installed, unless "Auto-install official updates" is on. The sources are switched under Settings, General, Sources: "Official plugins from GitHub" and "Local plugin folder". The plugin details show the release date and earlier versions from the signed list, and a Report a problem button that opens the issues page of dotChaosGate/plugins.

Testing versions come from `pluginmaster-testing.json` on the same release, signed the same way with its own serial. Turn on "Testing versions" under Settings, General, Sources, then "Testing versions" in a plugin's details. A testing version is offered only when it is higher than the normal one, and automatic updates install it only for plugins you opted in. Its card shows TESTING. Revocations in either list apply to everyone, but one in the testing list never reaches a version that was released normally. Testing entries are signed so they cannot be moved into the main list.

The list itself is signed too, with a serial that grows with each publish. ChaosGate keeps the newest list it has seen and refuses an older one. The list can revoke a plugin version and every older one: a revoked version is not loaded or installed, its card shows REVOKED with the reason, and a newer version is offered when there is one. Nothing is deleted. Revocations apply from the saved list at startup, also offline.

`chaosgate-release.json` can name game versions the overlay must not load on. The launcher then starts the game without the overlay and says why on the Overlay line. A game started another way loads no plugins on those versions and shows the reason. While the list names any version, a game whose version cannot be read is treated the same.

Only HTTPS downloads from the releases of these two repos on `github.com` are allowed; `objects.githubusercontent.com` and `release-assets.githubusercontent.com` only as GitHub's redirects. Downloads go to the ChaosGate data folder, never into the game folder.

### Releasing (maintainers)

1. Once: `dotnet run --project tools/ChaosGate.Sign -c Release -- keygen --keys-file framework/ChaosGate.Framework/OfficialKeys.cs`, then `backup --out <file>`. The private key stays in `%USERPROFILE%\.chaosgate-signing`, protected for the current Windows user. Ship a ChaosGate build with the new key before releasing plugins with it.
2. Bump the plugin's `Version`, then `publish.ps1 -Release -Plugins Name1,Name2 -LauncherConfig <install>\Data\launcher.json`. It builds the plugins without private code, checks them for private strings, signs them and updates `dist/plugin-release/pluginmaster.json`.
3. Upload the zips, then `pluginmaster.json`, to the `plugins` release of dotChaosGate/plugins with the `gh` commands it prints.
   With `-Testing` it signs a testing version into `dist/plugin-testing/pluginmaster-testing.json` instead; the version must be higher than the normal one. A later normal release of the same version reuses the tested zip, so only the list is uploaded.
4. To revoke: `publish.ps1 -Revoke Name -UpTo 1.2.3 -Reason "..."` (`-UpTo all` for every version, `-Unrevoke Name` to lift it). To keep the overlay off on a game version: `publish.ps1 -OverlayOff v0.1.721a -Reason "..."` (`-OverlayOn` to lift it). Each prints one upload command, and refuses to start while an earlier signed edit has not been uploaded. Add `-Testing` to revoke in the testing list; there `-UpTo` must not be a version released normally, and `all` is refused for a plugin in the main list, unless you add `-Force`.
5. ChaosGate test versions: give the launcher a fourth version part (`0.8.7.1`), then `publish.ps1 -ReleaseApp -Beta -Notes "..."`. It signs into `dist/app-beta` for the rolling `beta` prerelease and prints the upload commands. Launchers get it only with "Include test versions" on in About.
