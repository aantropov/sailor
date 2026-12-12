using System.Runtime.InteropServices;

namespace SailorEditor.Protocol;

internal static class EngineProtocolNative
{
#if MACCATALYST
    // Keep one engine handle for the editor process, including runtime restarts.
    static readonly Lazy<nint> bundledEngine = new(LoadBundledEngine);

    static EngineProtocolNative()
    {
        NativeLibrary.SetDllImportResolver(
            typeof(EngineProtocolNative).Assembly,
            static (libraryName, assembly, searchPath) =>
            {
                if (libraryName != EngineLibrary)
                {
                    return nint.Zero;
                }

                return bundledEngine.Value;
            });
    }

    static nint LoadBundledEngine()
    {
        var bundledPath = Path.GetFullPath(Path.Combine(
            AppContext.BaseDirectory, "..", "Resources", $"{EngineLibrary}.dylib"));
        return MacEngineLibraryLoader.Load(bundledPath);
    }
#endif

#if LINUX
#if DEBUG
    public const string Configuration = "Debug";
#else
    public const string Configuration = "Release";
#endif
    const string EngineLibrary = "Sailor-" + Configuration + ".so";
#elif MACCATALYST
#if DEBUG
    public const string Configuration = "Debug";
#else
    public const string Configuration = "Release";
#endif
    const string EngineLibrary = "Sailor-" + Configuration;
#elif DEBUG
    public const string Configuration = "RelWithDebInfo";
    const string EngineLibrary = "Sailor-" + Configuration + ".dll";
#else
    public const string Configuration = "Release";
    const string EngineLibrary = "Sailor-" + Configuration + ".dll";
#endif

    [DllImport(EngineLibrary, ExactSpelling = true, CallingConvention = CallingConvention.Cdecl)]
    internal static extern nuint SailorSimplifyWorldChunk([Out] uint[] destination, [In] uint[] indices, nuint indexCount,
        nint vertices, nuint vertexCount, nuint targetIndexCount, float error);

#if LINUX
    [DllImport(EngineLibrary, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int SailorProtocolCopyLinuxViewportFrame(
        [Out] byte[] destination, ulong capacity, out uint width, out uint height,
        out uint stride, ref ulong frameIndex);

    [DllImport(EngineLibrary, CallingConvention = CallingConvention.Cdecl)]
    internal static extern void SailorProtocolPollLinuxWindowEvents();
#endif

    [DllImport(
        EngineLibrary,
        EntryPoint = "SailorProtocolStartLocalHost",
        ExactSpelling = true,
        CallingConvention = CallingConvention.Cdecl)]
    internal static extern int SailorProtocolStartLocalHost(
        [In] byte[] initializeRequestData,
        uint initializeRequestSize,
        ushort port,
        [MarshalAs(UnmanagedType.LPUTF8Str)] string authorizationToken,
        uint authorizationTokenSize);

    [DllImport(
        EngineLibrary,
        EntryPoint = "SailorProtocolRequestLocalHostStop",
        ExactSpelling = true,
        CallingConvention = CallingConvention.Cdecl)]
    internal static extern void SailorProtocolRequestLocalHostStop();

    [DllImport(
        EngineLibrary,
        EntryPoint = "SailorProtocolStopLocalHost",
        ExactSpelling = true,
        CallingConvention = CallingConvention.Cdecl)]
    internal static extern int SailorProtocolStopLocalHost(
        [MarshalAs(UnmanagedType.I1)] bool shutdownEngine);

#if MACCATALYST
    [DllImport(
        EngineLibrary,
        EntryPoint = "SailorProtocolSetMacViewportHost",
        ExactSpelling = true,
        CallingConvention = CallingConvention.Cdecl)]
    internal static extern int SailorProtocolSetMacViewportHost(ulong viewportId, nint layer);
#endif

#if WINDOWS
    [DllImport(
        EngineLibrary,
        EntryPoint = "SailorProtocolSetWindowsViewportHost",
        ExactSpelling = true,
        CallingConvention = CallingConvention.Cdecl)]
    internal static extern int SailorProtocolSetWindowsViewportHost(
        ulong viewportId,
        nint swapChainPanelInspectable,
        float compositionScale);
#endif
}
