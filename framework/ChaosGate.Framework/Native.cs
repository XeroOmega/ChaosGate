using System.Numerics;
using System.Runtime.InteropServices;

namespace ChaosGate;

// Mirror of overlay/src/api.h. Field order is the ABI.
// SuppressGCTransition only on calls that take no lock, never block, never log, never bake glyphs and never call back into .NET.
[StructLayout(LayoutKind.Sequential)]
internal unsafe struct NativeApi
{
    public uint Size;
    public uint Version;

    public delegate* unmanaged<byte*, void> Log;
    public delegate* unmanaged<nint> WindowHandle;
    public delegate* unmanaged<byte*> ClientVersion;
    public delegate* unmanaged<char*> HomeDir;
    public delegate* unmanaged[SuppressGCTransition]<byte> MenuOpen;
    public delegate* unmanaged<byte, void> SetMenuOpen;
    public delegate* unmanaged<byte> DiagnosticsOpen;
    public delegate* unmanaged<byte, void> SetDiagnosticsOpen;
    public delegate* unmanaged<byte> GameFocused;
    public delegate* unmanaged<uint, byte, void> PostKey;
    public delegate* unmanaged[SuppressGCTransition]<double> Time;

    public delegate* unmanaged<byte*, byte*, int, byte> Begin;
    public delegate* unmanaged<void> End;
    public delegate* unmanaged<byte*, Vec2, int, int, byte> BeginChild;
    public delegate* unmanaged<void> EndChild;
    public delegate* unmanaged[SuppressGCTransition]<Vec2, int, void> SetNextWindowPos;
    public delegate* unmanaged[SuppressGCTransition]<Vec2, int, void> SetNextWindowSize;
    public delegate* unmanaged[SuppressGCTransition]<Vec2, Vec2, void> SetNextWindowSizeConstraints;
    public delegate* unmanaged[SuppressGCTransition]<float, void> SetNextWindowBgAlpha;

    public delegate* unmanaged<byte*, void> Text;
    public delegate* unmanaged<Vec4, byte*, void> TextColored;
    public delegate* unmanaged<byte*, void> TextDisabled;
    public delegate* unmanaged<byte*, void> TextWrapped;
    public delegate* unmanaged<byte*, byte*, void> LabelText;
    public delegate* unmanaged<byte*, void> BulletText;
    public delegate* unmanaged<byte*, void> SetTooltip;

    public delegate* unmanaged<byte*, Vec2, byte> Button;
    public delegate* unmanaged<byte*, byte> SmallButton;
    public delegate* unmanaged<byte*, byte*, byte> Checkbox;
    public delegate* unmanaged<byte*, byte, byte> RadioButton;
    public delegate* unmanaged<byte*, byte, int, Vec2, byte> Selectable;
    public delegate* unmanaged<byte*, float*, float, float, byte*, byte> SliderFloat;
    public delegate* unmanaged<byte*, int*, int, int, byte*, byte> SliderInt;
    public delegate* unmanaged<byte*, int*, int, byte> InputInt;
    public delegate* unmanaged<byte*, float*, float, byte*, byte> InputFloat;
    public delegate* unmanaged<byte*, byte*, int, int, byte> InputText;
    public delegate* unmanaged<byte*, byte*, byte*, int, int, byte> InputTextWithHint;
    public delegate* unmanaged<byte*, int*, byte*, byte> Combo;
    public delegate* unmanaged<float, Vec2, byte*, void> ProgressBar;
    public delegate* unmanaged<byte*, int, byte> CollapsingHeader;
    public delegate* unmanaged<byte*, byte> TreeNode;
    public delegate* unmanaged<void> TreePop;

    public delegate* unmanaged<void> Separator;
    public delegate* unmanaged<byte*, void> SeparatorText;
    public delegate* unmanaged[SuppressGCTransition]<float, float, void> SameLine;
    public delegate* unmanaged[SuppressGCTransition]<void> Spacing;
    public delegate* unmanaged[SuppressGCTransition]<Vec2, void> Dummy;
    public delegate* unmanaged[SuppressGCTransition]<float, void> Indent;
    public delegate* unmanaged[SuppressGCTransition]<float, void> Unindent;
    public delegate* unmanaged[SuppressGCTransition]<void> BeginGroup;
    public delegate* unmanaged<void> EndGroup;
    public delegate* unmanaged[SuppressGCTransition]<Vec2> ContentRegionAvail;
    public delegate* unmanaged[SuppressGCTransition]<float, void> SetNextItemWidth;
    public delegate* unmanaged[SuppressGCTransition]<float> FrameHeight;
    public delegate* unmanaged<byte*, Vec2> CalcTextSize;
    public delegate* unmanaged[SuppressGCTransition]<void> AlignTextToFramePadding;

    public delegate* unmanaged<byte*, int, byte> BeginTabBar;
    public delegate* unmanaged<void> EndTabBar;
    public delegate* unmanaged<byte*, byte*, int, byte> BeginTabItem;
    public delegate* unmanaged<void> EndTabItem;
    public delegate* unmanaged<byte*, int, int, Vec2, byte> BeginTable;
    public delegate* unmanaged<void> EndTable;
    public delegate* unmanaged<byte*, int, float, void> TableSetupColumn;
    public delegate* unmanaged<void> TableHeadersRow;
    public delegate* unmanaged<void> TableNextRow;
    public delegate* unmanaged<byte> TableNextColumn;

    public delegate* unmanaged[SuppressGCTransition]<byte*, void> PushId;
    public delegate* unmanaged<void> PopId;
    public delegate* unmanaged[SuppressGCTransition]<byte> IsItemHovered;
    public delegate* unmanaged[SuppressGCTransition]<byte> IsWindowHovered;
    public delegate* unmanaged[SuppressGCTransition]<int, Vec4, void> PushStyleColor;
    public delegate* unmanaged<int, void> PopStyleColor;
    public delegate* unmanaged[SuppressGCTransition]<int, float, void> PushStyleVar;
    public delegate* unmanaged[SuppressGCTransition]<int, Vec2, void> PushStyleVar2;
    public delegate* unmanaged<int, void> PopStyleVar;
    public delegate* unmanaged[SuppressGCTransition]<byte, void> BeginDisabled;
    public delegate* unmanaged<void> EndDisabled;
    public delegate* unmanaged<byte*, byte> BeginPopupContextItem;
    public delegate* unmanaged<byte*, void> OpenPopup;
    public delegate* unmanaged<byte*, byte> BeginPopup;
    public delegate* unmanaged<byte*, byte*, int, byte> BeginPopupModal;
    public delegate* unmanaged<void> EndPopup;
    public delegate* unmanaged<void> CloseCurrentPopup;

    public delegate* unmanaged<int, Vec4, void> StyleSetColor;
    public delegate* unmanaged<StyleParams*, void> StyleSetParams;
    public delegate* unmanaged[SuppressGCTransition]<int, Vec2, Vec2, Vec4, float, void> DrawLine;
    public delegate* unmanaged[SuppressGCTransition]<int, Vec2, Vec2, Vec4, float, float, void> DrawRect;
    public delegate* unmanaged[SuppressGCTransition]<int, Vec2, Vec2, Vec4, float, void> DrawRectFilled;
    public delegate* unmanaged[SuppressGCTransition]<int, Vec2, Vec2, Vec4, Vec4, Vec4, Vec4, void> DrawRectGradient;
    public delegate* unmanaged[SuppressGCTransition]<int, Vec2, Vec2, Vec2, Vec4, void> DrawTriangleFilled;
    public delegate* unmanaged<int, Vec2, Vec4, byte*, int, float, void> DrawText;
    public delegate* unmanaged[SuppressGCTransition]<Vec2> WindowPos;
    public delegate* unmanaged[SuppressGCTransition]<Vec2> WindowSize;
    public delegate* unmanaged[SuppressGCTransition]<Vec2> CursorScreenPos;
    public delegate* unmanaged[SuppressGCTransition]<Vec2, void> SetCursorScreenPos;
    public delegate* unmanaged[SuppressGCTransition]<Vec2> ItemRectMin;
    public delegate* unmanaged[SuppressGCTransition]<Vec2> ItemRectMax;
    public delegate* unmanaged[SuppressGCTransition]<Vec2> DisplaySize;
    public delegate* unmanaged[SuppressGCTransition]<int, float, void> PushFont;
    public delegate* unmanaged<void> PopFont;
    public delegate* unmanaged<byte*, float*, int, byte> ColorEdit4;
    public delegate* unmanaged[SuppressGCTransition]<uint> ToggleKey;
    public delegate* unmanaged<uint, void> SetToggleKey;
    public delegate* unmanaged[SuppressGCTransition]<byte> IsItemClicked;
    public delegate* unmanaged<void> SetNextWindowFocus;
    public delegate* unmanaged<byte> BeginTooltip;
    public delegate* unmanaged<void> EndTooltip;
    public delegate* unmanaged[SuppressGCTransition]<Vec2> MousePos;

    public delegate* unmanaged<ulong> ImageBase;
    public delegate* unmanaged<ulong, ulong> AbsAddress;
    public delegate* unmanaged<byte*, byte*, ulong> ResolveSig;
    public delegate* unmanaged<ulong, void*, uint, uint> ReadMem;
    public delegate* unmanaged<ulong, uint, byte> ProbeMem;
    public delegate* unmanaged<int, ulong, byte> RootArm;
    public delegate* unmanaged<int, void> RootDisarm;
    public delegate* unmanaged<int, ulong*, ulong*, byte> RootLatest;
    public delegate* unmanaged<void> RootMaintain;
    public delegate* unmanaged[SuppressGCTransition]<byte> TextInputActive;
    public delegate* unmanaged<byte*, byte> GraphicsCommand;
    public delegate* unmanaged<byte> GraphicsState;
    public delegate* unmanaged[SuppressGCTransition]<void> UiCheckpoint;
    public delegate* unmanaged[SuppressGCTransition]<byte> UiRecover;
    public delegate* unmanaged<uint, uint, void*, uint, uint> TextureCreate;
    public delegate* unmanaged<uint, void*, uint, byte> TextureUpdate;
    public delegate* unmanaged<uint, void> TextureDestroy;
    public delegate* unmanaged<int, uint, Vec2, Vec2, Vec2, Vec2, Vec4, void> DrawImage;
    public delegate* unmanaged[SuppressGCTransition]<int, Vec2*, int, Vec4, void> DrawPolygon;
    public delegate* unmanaged[SuppressGCTransition]<int, Vec2*, int, Vec4, float, byte, void> DrawPolyline;
#if CHAOSGATE_EXT
    public void* Ext0;
#endif
    public delegate* unmanaged<int> TexSwapState;
    public delegate* unmanaged<TexSwapKey*, void*, uint, byte*, uint> TexSwapAdd;
    public delegate* unmanaged<uint, void> TexSwapRemove;
    public delegate* unmanaged<uint, byte, byte> TexSwapEnable;
    public delegate* unmanaged<uint, TexSwapInfo*, byte> TexSwapInfo;
    public delegate* unmanaged<TexSwapKey*, void*, uint, uint, uint, byte*, uint> TexSwapAddScaled;
    public delegate* unmanaged<uint, TexSwapShown*, byte> TexSwapShown;
    public delegate* unmanaged<TexTextFont*, byte> TexTextFont;
    public delegate* unmanaged<TexTextGlyphs*, byte> TexTextGlyphs;
    public delegate* unmanaged<uint, uint, byte> TexTextMode;
    public delegate* unmanaged<TexTextStats*, byte> TexTextStats;
    public delegate* unmanaged<ulong, uint, uint, uint*, byte> MemCompareExchange;
    public delegate* unmanaged[SuppressGCTransition]<byte> ClientUiHidden;
    public delegate* unmanaged[SuppressGCTransition]<byte, void> UiSuppress;

    // Rows of the 32-byte layout before ArtFormat; the framework uses TexStreamOpen2.
    public delegate* unmanaged<byte*, void*, uint, uint, uint> TexStreamOpen;
    public delegate* unmanaged<uint, void> TexStreamClose;

    public delegate* unmanaged<byte> RootMode;
    public delegate* unmanaged<int, ulong, uint*, byte> RootArmEx;
    // Takes the overlay's code-write lock.
    public delegate* unmanaged<ulong, uint, byte*, byte*, byte, byte> CodeSwap;

    public delegate* unmanaged<NativeCrtState*, uint, byte> CrtState;
    public delegate* unmanaged<NativePostFilter*, uint, void> PostFilterSet;
    public delegate* unmanaged<byte> PostFilterStatus;

    // Take the overlay's code-write lock.
    public delegate* unmanaged<byte*, uint, byte, uint*, ulong> CaveAt;
    public delegate* unmanaged<byte*, ulong, uint, byte*, uint, byte> CaveWrite;

    public delegate* unmanaged<byte*, StreamedTexture*, uint, uint, uint> TexStreamOpen2;
    public delegate* unmanaged<byte*, uint, byte> PostFilterMessage;
    public delegate* unmanaged<void> UiOwnWindow;
    public delegate* unmanaged[SuppressGCTransition]<byte> UltrawideState;

    public delegate* unmanaged[SuppressGCTransition]<byte> HudLayoutState;
    public delegate* unmanaged<NativeHudGroup*, uint, uint, byte> HudLayoutSet;
    public delegate* unmanaged[SuppressGCTransition]<uint> HudLayoutSeenGroups;
    public delegate* unmanaged<NativeHudSeen*, uint, uint> HudLayoutSeenClips;

    public delegate* unmanaged<byte*, void> UiPanelsBegin;
    public delegate* unmanaged<void> UiPanelsEnd;
    public delegate* unmanaged<NativePanelMove*, uint, uint, byte> UiPanelsSet;
    public delegate* unmanaged<NativePanel*, uint, uint> UiPanelsSeen;
    public delegate* unmanaged<NativeHudInfo*, uint, byte> HudLayoutInfo;
    public delegate* unmanaged<byte, int, float, void> SmoothFieldsSet;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct NativeHudInfo
{
    public byte Ultrawide, R0, R1, R2;
    public float AreaX, AreaY, AreaWidth, AreaHeight;
    public fixed float Stock[24 * 4];
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct NativePanelMove
{
    public fixed byte Key[128];
    public float OffsetX, OffsetY, Scale;
    public uint Flags;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct NativePanel
{
    public fixed byte Key[128];
    public Vec2 Pos, Size, Anchor;
}

[StructLayout(LayoutKind.Sequential)]
internal struct NativeHudRule
{
    public int MinLeft, MaxLeft, MinTop, MaxTop, MinRight, MaxRight, MinBottom, MaxBottom;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct NativeHudGroup
{
    public const int MaxRules = 16;
    public float OffsetX, OffsetY, Scale;
    public uint Flags;
    public int Left, Top, Right, Bottom;
    public uint RuleCount;
    public fixed int Rules[MaxRules * 8];
}

[StructLayout(LayoutKind.Sequential)]
internal struct NativeHudSeen
{
    public int Left, Top, Right, Bottom;
    public uint Hits;
    public int Group;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct NativePostFilter
{
    public uint Kind, Resolution;
    public float Thickness, Scanline, Mask, Curvature, Sharpness, Corners, Gain, Saturation;
    public byte* Preset, Library;
    public uint Area, Overlay;
    public byte* Params;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct NativeCrtState
{
    public byte Available, Kind, Aspect, ImageFilter;
    public uint CrtResolution;
    public float Thickness, Gain, Saturation;
    public fixed float Controls[14];
    public Vec2 PicturePos, PictureSize;
}

[StructLayout(LayoutKind.Sequential)]
internal struct TexSwapKey
{
    public uint Width, Height, Format, Match;
    public ulong Hash;
}

[StructLayout(LayoutKind.Sequential)]
internal struct TexSwapInfo
{
    public ulong Hits;
    public uint Enabled, LastFormat;
}

[StructLayout(LayoutKind.Sequential)]
internal struct TexSwapShown
{
    public uint Scale, Loaded, Pending, Flags;
}

[StructLayout(LayoutKind.Sequential)]
internal struct StyleParams
{
    public float Alpha, WindowRounding, ChildRounding, FrameRounding, PopupRounding, ScrollbarRounding, GrabRounding, TabRounding;
    public float WindowBorderSize, ChildBorderSize, PopupBorderSize, FrameBorderSize;
    public Vec2 WindowPadding, FramePadding, ItemSpacing, ItemInnerSpacing, WindowTitleAlign;
    public float FontScale;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct ManagedApi
{
    public uint Size;
    public delegate* unmanaged<void> Draw;
    public delegate* unmanaged<nint, uint, ulong, long, long*, byte> WindowMessage;
}

[StructLayout(LayoutKind.Sequential)]
internal struct Vec2
{
    public float X, Y;
    public Vec2(float x, float y) { X = x; Y = y; }
    public static implicit operator Vec2(Vector2 v) => new(v.X, v.Y);
    public static implicit operator Vector2(Vec2 v) => new(v.X, v.Y);
}

[StructLayout(LayoutKind.Sequential)]
internal struct Vec4
{
    public float X, Y, Z, W;
    public static implicit operator Vec4(Vector4 v) => new() { X = v.X, Y = v.Y, Z = v.Z, W = v.W };
}

internal static unsafe class Native
{
#if CHAOSGATE_EXT
    public const uint ApiVersion = 34;
#else
    public const uint ApiVersion = 33;
#endif
    public static NativeApi* Api;
    private static string? _clientVersion;

    // The overlay reads the version once, before the framework starts.
    public static string ClientVersion() => _clientVersion ??= new string((sbyte*)Api->ClientVersion());
}
