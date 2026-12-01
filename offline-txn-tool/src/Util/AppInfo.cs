using System.Reflection;

namespace Pml3OfflineTool.Util;

/// <summary>Version / release date, stamped at build time from pml3app (version file + RELEASE_DATE in config.c).</summary>
public static class AppInfo
{
    public const string Name = "PML3 Offline Transaction Tool";

    public static string Version { get; } =
        typeof(AppInfo).Assembly.GetCustomAttribute<AssemblyInformationalVersionAttribute>()?.InformationalVersion ?? "0.0.0";

    public static string ReleaseDate { get; } =
        typeof(AppInfo).Assembly.GetCustomAttributes<AssemblyMetadataAttribute>()
            .FirstOrDefault(a => a.Key == "ReleaseDate")?.Value ?? "unknown";

    /// <summary>Folder that holds the exe (works for single-file publish too).</summary>
    public static string BaseDir { get; } = AppContext.BaseDirectory;

    public static string Resolve(string path) =>
        Path.IsPathRooted(path) ? path : Path.GetFullPath(Path.Combine(BaseDir, path));

    public static string Banner =>
        $"{Name}  |  Version : {Version}  |  Date : {ReleaseDate}";
}
