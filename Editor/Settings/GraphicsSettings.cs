using System.Globalization;
using YamlDotNet.RepresentationModel;

namespace SailorEditor.Settings;

public enum GraphicsQualityLevel
{
    Ultra,
    High,
    Medium,
    Low,
    VeryLow,
}

public enum EditorQualitySelection
{
    ProjectDefault,
    Ultra,
    High,
    Medium,
    Low,
    VeryLow,
}

public enum GraphicsShadowQuality
{
    High,
    Medium,
    Low,
    VeryLow,
}

public enum GraphicsStatsMode
{
    None,
    RenderStats,
    RenderStatsAndQueries,
}

public enum RuntimeGIProbesEditorBudget
{
    Eco = 0,
    Balanced
}

public enum RuntimeGIProbesEditorDebugView
{
    Lit = 0,
    IndirectOnly,
    Probes,
    Bricks,
    Validity,
    Visibility,
    Residency,
    Fallback,
    Subdivisions
}

public sealed record RuntimeGIProbesQualitySettings
{
    public const int CurrentVersion = 1;

    public int Version { get; init; } = CurrentVersion;
    public bool Enabled { get; init; }
    public int MaxActiveProbes { get; init; } = 8192;
    public double SpacingMultiplier { get; init; } = 1.0;
    public int InitialSamplesPerProbe { get; init; } = 16;
    public int TargetSamplesPerProbe { get; init; } = 64;
    public int WorkerCount { get; init; } = 2;
    public double CpuDutyFraction { get; init; } = 0.25;
    public double CpuBudgetMilliseconds { get; init; } = 4.0;
    public double MaxPublicationsPerSecond { get; init; } = 8.0;
    public double InitialPublicationCoverage { get; init; } = 0.125;
    public int MaxDirtyUploadBytesPerFrame { get; init; } = 2 * 1024 * 1024;
}

public sealed record ContactShadowSettings
{
    public double Strength { get; init; }
    public double Distance { get; init; } = 15;
    public double RayLength { get; init; } = 0.72;
    public int Steps { get; init; } = 12;
    public double Thickness { get; init; } = 0.18;
    public double Bias { get; init; } = 0.012;
}

public readonly record struct GraphicsResolution(int Width, int Height);

public sealed record GraphicsQualityPresetSettings
{
    public double ResolutionFactor { get; init; }
    public GraphicsResolution MaxResolution { get; init; }
    public int FpsCap { get; init; }
    public int MsaaSamples { get; init; }
    public GraphicsShadowQuality ShadowQuality { get; init; }
    public double ShadowBias { get; init; }
    public double ShadowDistance { get; init; } = 200.0;
    public double DistantShadowDistance { get; init; }
    public int ShadowCascadeCount { get; init; }
    public IReadOnlyList<int> ShadowCascadeResolutions { get; init; } = [];
    public ContactShadowSettings ContactShadows { get; init; } = new();
    public bool SupportSoftShadows { get; init; }
    public double CloudsResolutionMultiplier { get; init; }
    public bool CloudsDithering { get; init; }
    public int SkyResolution { get; init; }
    public bool CacheSkyEnvironmentMaps { get; init; }
    public int TextureStreamingBudgetMiB { get; init; }
    public int TextureStreamingHysteresisMiB { get; init; } = 64;
    public int VegetationInstanceBudget { get; init; }
    public int LodBias { get; init; }
    public bool EnableGlobalIllumination { get; init; } = true;
    public int MaxGiProbeStatesPerSnapshot { get; init; }
    public RuntimeGIProbesQualitySettings RuntimeGIProbes { get; init; } = new();
}

public sealed record GraphicsQualityPresets
{
    public GraphicsQualityPresetSettings Ultra { get; init; } = new();
    public GraphicsQualityPresetSettings High { get; init; } = new();
    public GraphicsQualityPresetSettings Medium { get; init; } = new();
    public GraphicsQualityPresetSettings Low { get; init; } = new();
    public GraphicsQualityPresetSettings VeryLow { get; init; } = new();

    public GraphicsQualityPresetSettings Get(GraphicsQualityLevel quality)
        => quality switch
        {
            GraphicsQualityLevel.Ultra => Ultra,
            GraphicsQualityLevel.High => High,
            GraphicsQualityLevel.Medium => Medium,
            GraphicsQualityLevel.Low => Low,
            GraphicsQualityLevel.VeryLow => VeryLow,
            _ => throw new ArgumentOutOfRangeException(nameof(quality))
        };

    public GraphicsQualityPresets With(
        GraphicsQualityLevel quality,
        GraphicsQualityPresetSettings settings)
        => quality switch
        {
            GraphicsQualityLevel.Ultra => this with { Ultra = settings },
            GraphicsQualityLevel.High => this with { High = settings },
            GraphicsQualityLevel.Medium => this with { Medium = settings },
            GraphicsQualityLevel.Low => this with { Low = settings },
            GraphicsQualityLevel.VeryLow => this with { VeryLow = settings },
            _ => throw new ArgumentOutOfRangeException(nameof(quality))
        };
}

public sealed record ProjectGraphicsSettings
{
    public GraphicsQualityLevel DefaultQuality { get; init; } = GraphicsQualityLevel.High;
    public int MaxFramesInFlight { get; init; } = 2;
    public GraphicsQualityPresets Presets { get; init; } = GraphicsSettingsDefaults.Presets;
}

public sealed record ProjectSettingsDocument
{
    public const int CurrentVersion = 1;

    public int SettingsVersion { get; init; } = CurrentVersion;
    public ProjectGraphicsSettings Graphics { get; init; } = new();
}

public sealed record EditorGraphicsSettings
{
    public EditorQualitySelection SelectedQuality { get; init; } = EditorQualitySelection.ProjectDefault;
    public GraphicsStatsMode StatsMode { get; init; } = GraphicsStatsMode.None;
    public bool RuntimeGIProbesPreviewEnabled { get; init; }
    public RuntimeGIProbesEditorBudget RuntimeGIProbesBudget { get; init; } =
        RuntimeGIProbesEditorBudget.Eco;
    public RuntimeGIProbesEditorDebugView RuntimeGIProbesDebugView { get; init; } =
        RuntimeGIProbesEditorDebugView.Lit;
}

public sealed record WorkspaceEditorSettingsDocument
{
    public const int CurrentVersion = 1;

    public int SettingsVersion { get; init; } = CurrentVersion;
    public EditorGraphicsSettings Graphics { get; init; } = new();
}

public static class GraphicsSettingsDefaults
{
    public static GraphicsQualityPresets Presets { get; } = new()
    {
        Ultra = new GraphicsQualityPresetSettings
        {
            ResolutionFactor = 1.0,
            FpsCap = 120,
            MsaaSamples = 8,
            ShadowQuality = GraphicsShadowQuality.High,
            ShadowBias = 1.25,
            ShadowCascadeCount = 4,
            ShadowCascadeResolutions = [4096, 2048, 2048, 1024],
            SupportSoftShadows = true,
            CloudsResolutionMultiplier = 1.0,
            CloudsDithering = false,
            SkyResolution = 512,
            VegetationInstanceBudget = 16384,
            LodBias = -1,
            MaxGiProbeStatesPerSnapshot = 4,
            RuntimeGIProbes = new RuntimeGIProbesQualitySettings
            {
                MaxActiveProbes = 16384,
                CpuDutyFraction = 0.5
            }
        },
        High = new GraphicsQualityPresetSettings
        {
            ResolutionFactor = 1.0,
            FpsCap = 120,
            MsaaSamples = 4,
            ShadowQuality = GraphicsShadowQuality.High,
            ShadowBias = 1.25,
            ShadowCascadeCount = 4,
            ShadowCascadeResolutions = [2048, 2048, 1024, 1024],
            SupportSoftShadows = true,
            CloudsResolutionMultiplier = 0.75,
            CloudsDithering = false,
            SkyResolution = 256,
            VegetationInstanceBudget = 8192,
            LodBias = 0,
            MaxGiProbeStatesPerSnapshot = 3,
            RuntimeGIProbes = new RuntimeGIProbesQualitySettings()
        },
        Medium = new GraphicsQualityPresetSettings
        {
            ResolutionFactor = 0.85,
            FpsCap = 120,
            MsaaSamples = 2,
            ShadowQuality = GraphicsShadowQuality.Medium,
            ShadowBias = 1.25,
            ShadowCascadeCount = 3,
            ShadowCascadeResolutions = [2048, 1024, 512],
            SupportSoftShadows = true,
            CloudsResolutionMultiplier = 0.5,
            CloudsDithering = false,
            SkyResolution = 256,
            VegetationInstanceBudget = 4096,
            LodBias = 0,
            MaxGiProbeStatesPerSnapshot = 2,
            RuntimeGIProbes = new RuntimeGIProbesQualitySettings
            {
                MaxActiveProbes = 4096,
                CpuDutyFraction = 0.2,
                MaxPublicationsPerSecond = 6.0
            }
        },
        Low = new GraphicsQualityPresetSettings
        {
            ResolutionFactor = 0.7,
            FpsCap = 120,
            MsaaSamples = 1,
            ShadowQuality = GraphicsShadowQuality.Low,
            ShadowBias = 1.25,
            ShadowCascadeCount = 2,
            ShadowCascadeResolutions = [1024, 512],
            SupportSoftShadows = false,
            CloudsResolutionMultiplier = 0.25,
            CloudsDithering = false,
            SkyResolution = 128,
            VegetationInstanceBudget = 2048,
            LodBias = 1,
            MaxGiProbeStatesPerSnapshot = 2,
            RuntimeGIProbes = new RuntimeGIProbesQualitySettings
            {
                MaxActiveProbes = 2048,
                TargetSamplesPerProbe = 32,
                CpuDutyFraction = 0.15,
                MaxPublicationsPerSecond = 4.0
            }
        },
        VeryLow = new GraphicsQualityPresetSettings
        {
            ResolutionFactor = 0.5,
            FpsCap = 120,
            MsaaSamples = 1,
            ShadowQuality = GraphicsShadowQuality.VeryLow,
            ShadowBias = 1.25,
            ShadowCascadeCount = 1,
            ShadowCascadeResolutions = [512],
            SupportSoftShadows = false,
            CloudsResolutionMultiplier = 0.125,
            CloudsDithering = false,
            SkyResolution = 64,
            VegetationInstanceBudget = 512,
            LodBias = 2,
            MaxGiProbeStatesPerSnapshot = 1,
            RuntimeGIProbes = new RuntimeGIProbesQualitySettings
            {
                MaxActiveProbes = 2048,
                InitialSamplesPerProbe = 16,
                TargetSamplesPerProbe = 16,
                CpuDutyFraction = 0.1,
                MaxPublicationsPerSecond = 2.0
            }
        }
    };

    public static ProjectSettingsDocument Project { get; } = new()
    {
        SettingsVersion = ProjectSettingsDocument.CurrentVersion,
        Graphics = new ProjectGraphicsSettings
        {
            DefaultQuality = GraphicsQualityLevel.High,
            Presets = Presets
        }
    };

    public static WorkspaceEditorSettingsDocument Editor { get; } = new()
    {
        SettingsVersion = WorkspaceEditorSettingsDocument.CurrentVersion,
        Graphics = new EditorGraphicsSettings
        {
            SelectedQuality = EditorQualitySelection.ProjectDefault,
            StatsMode = GraphicsStatsMode.None,
            RuntimeGIProbesPreviewEnabled = false,
            RuntimeGIProbesBudget = RuntimeGIProbesEditorBudget.Eco,
            RuntimeGIProbesDebugView = RuntimeGIProbesEditorDebugView.Lit
        }
    };
}

public sealed record GraphicsSettingsValidationIssue(string Path, string Message);

public sealed record GraphicsSettingsValidationResult(
    IReadOnlyList<GraphicsSettingsValidationIssue> Issues)
{
    public static GraphicsSettingsValidationResult Success { get; } = new([]);

    public bool IsValid => Issues.Count == 0;
}

public static class GraphicsSettingsValidator
{
    static readonly int[] SupportedMsaaSamples = [1, 2, 4, 8];

    public static GraphicsSettingsValidationResult Validate(
        ProjectSettingsDocument? document)
    {
        var issues = new List<GraphicsSettingsValidationIssue>();
        if (document is null)
        {
            issues.Add(new GraphicsSettingsValidationIssue(
                "ProjectSettings",
                "Project settings document is required."));
            return new GraphicsSettingsValidationResult(issues);
        }

        if (document.SettingsVersion != ProjectSettingsDocument.CurrentVersion)
        {
            issues.Add(new GraphicsSettingsValidationIssue(
                "settingsVersion",
                $"Unsupported project settings version '{document.SettingsVersion}'. Supported version is '{ProjectSettingsDocument.CurrentVersion}'."));
        }

        if (!Enum.IsDefined(document.Graphics.DefaultQuality))
        {
            issues.Add(new GraphicsSettingsValidationIssue(
                "graphics.defaultQuality",
                "Default quality must be one of Ultra, High, Medium, Low, or VeryLow."));
        }

        if (document.Graphics.MaxFramesInFlight is < 1 or > 4)
        {
            issues.Add(new GraphicsSettingsValidationIssue(
                "graphics.maxFramesInFlight", "Frames in flight must be 1, 2, 3, or 4."));
        }

        foreach (var quality in Enum.GetValues<GraphicsQualityLevel>())
        {
            ValidatePreset(
                document.Graphics.Presets.Get(quality),
                $"graphics.presets.{quality}",
                issues);
        }

        return issues.Count == 0
            ? GraphicsSettingsValidationResult.Success
            : new GraphicsSettingsValidationResult(issues);
    }

    public static GraphicsSettingsValidationResult Validate(
        WorkspaceEditorSettingsDocument? document)
    {
        var issues = new List<GraphicsSettingsValidationIssue>();
        if (document is null)
        {
            issues.Add(new GraphicsSettingsValidationIssue(
                "EditorSettings",
                "Editor settings document is required."));
            return new GraphicsSettingsValidationResult(issues);
        }

        if (document.SettingsVersion != WorkspaceEditorSettingsDocument.CurrentVersion)
        {
            issues.Add(new GraphicsSettingsValidationIssue(
                "settingsVersion",
                $"Unsupported editor settings version '{document.SettingsVersion}'. Supported version is '{WorkspaceEditorSettingsDocument.CurrentVersion}'."));
        }

        if (!Enum.IsDefined(document.Graphics.SelectedQuality))
        {
            issues.Add(new GraphicsSettingsValidationIssue(
                "graphics.selectedQuality",
                "Selected quality must be ProjectDefault, Ultra, High, Medium, Low, or VeryLow."));
        }

        if (!Enum.IsDefined(document.Graphics.StatsMode))
        {
            issues.Add(new GraphicsSettingsValidationIssue(
                "graphics.statsMode",
                "Stats mode must be None, RenderStats, or RenderStatsAndQueries."));
        }

        if (!Enum.IsDefined(document.Graphics.RuntimeGIProbesBudget))
        {
            issues.Add(new GraphicsSettingsValidationIssue(
                "graphics.runtimeGIProbesBudget",
                "Runtime GI preview budget must be Eco or Balanced."));
        }

        if (!Enum.IsDefined(document.Graphics.RuntimeGIProbesDebugView))
        {
            issues.Add(new GraphicsSettingsValidationIssue(
                "graphics.runtimeGIProbesDebugView",
                "Runtime GI debug view is unsupported."));
        }

        return issues.Count == 0
            ? GraphicsSettingsValidationResult.Success
            : new GraphicsSettingsValidationResult(issues);
    }

    static void ValidatePreset(
        GraphicsQualityPresetSettings? preset,
        string path,
        ICollection<GraphicsSettingsValidationIssue> issues)
    {
        if (preset is null)
        {
            issues.Add(new GraphicsSettingsValidationIssue(
                path,
                "The fixed quality preset is required."));
            return;
        }

        if (!double.IsFinite(preset.ResolutionFactor) ||
            preset.ResolutionFactor is < 0.25 or > 2.0)
        {
            AddRangeIssue(issues, $"{path}.resolutionFactor", "Resolution factor", "0.25 and 2.0");
        }

        var (width, height) = preset.MaxResolution;
        if (width < 0 || height < 0 || (width == 0) != (height == 0))
        {
            issues.Add(new GraphicsSettingsValidationIssue(
                $"{path}.maxResolution", "Enter two positive dimensions or 0 × 0 for no limit."));
        }

        if (preset.FpsCap is < 1 or > 1000)
        {
            AddRangeIssue(issues, $"{path}.fpsCap", "FPS cap", "1 and 1000");
        }

        if (!SupportedMsaaSamples.Contains(preset.MsaaSamples))
        {
            issues.Add(new GraphicsSettingsValidationIssue(
                $"{path}.msaaSamples",
                "MSAA samples must be one of 1, 2, 4, or 8."));
        }

        if (!Enum.IsDefined(preset.ShadowQuality))
        {
            issues.Add(new GraphicsSettingsValidationIssue(
                $"{path}.shadowQuality",
                "Shadow quality must be High, Medium, Low, or VeryLow."));
        }

        if (!double.IsFinite(preset.ShadowBias) ||
            preset.ShadowBias is < -16.0 or > 16.0)
        {
            AddRangeIssue(issues, $"{path}.shadowBias", "Shadow bias", "-16 and 16");
        }

        if (preset.ShadowCascadeCount is < 1 or > 5)
        {
            AddRangeIssue(issues, $"{path}.shadowCascadeCount", "Shadow cascade count", "1 and 5");
        }

        if (!double.IsFinite(preset.ShadowDistance) ||
            preset.ShadowDistance is < 1.0 or > 10000.0)
        {
            AddRangeIssue(issues, $"{path}.shadowDistance", "Shadow distance", "1 and 10000 meters");
        }

        if (preset.DistantShadowDistance != 0 && (!double.IsFinite(preset.DistantShadowDistance) ||
            preset.DistantShadowDistance <= preset.ShadowDistance || preset.DistantShadowDistance > 100000 || preset.ShadowCascadeCount < 2))
        {
            issues.Add(new GraphicsSettingsValidationIssue($"{path}.distantShadowDistance", "The distant cascade needs two or more cascades and a distance above shadowDistance, up to 100000 meters."));
        }
        if (preset.ShadowCascadeResolutions is null ||
            preset.ShadowCascadeResolutions.Count != preset.ShadowCascadeCount)
        {
            issues.Add(new GraphicsSettingsValidationIssue(
                $"{path}.shadowCascadeResolutions",
                "The number of cascade resolutions must exactly match shadowCascadeCount."));
        }
        else
        {
            for (var index = 0; index < preset.ShadowCascadeResolutions.Count; ++index)
            {
                if (!IsPowerOfTwoInRange(preset.ShadowCascadeResolutions[index]))
                {
                    issues.Add(new GraphicsSettingsValidationIssue(
                        $"{path}.shadowCascadeResolutions[{index}]",
                        "Cascade resolution must be a power of two between 32 and 8192."));
                }
            }
        }

        if (!double.IsFinite(preset.CloudsResolutionMultiplier) ||
            preset.CloudsResolutionMultiplier is < 0.0625 or > 2.0)
        {
            AddRangeIssue(issues, $"{path}.cloudsResolutionMultiplier", "Clouds resolution multiplier", "0.0625 and 2.0");
        }

        if (!IsPowerOfTwoInRange(preset.SkyResolution))
        {
            issues.Add(new GraphicsSettingsValidationIssue(
                $"{path}.skyResolution",
                "Sky resolution must be a power of two between 32 and 8192."));
        }

        if (preset.TextureStreamingBudgetMiB is < 0 or > 65536)
        {
            AddRangeIssue(issues, $"{path}.textureStreamingBudgetMiB", "Texture budget in MiB", "0 and 65536");
        }
        if (preset.TextureStreamingHysteresisMiB is < 0 or >= 65536 ||
            (preset.TextureStreamingBudgetMiB > 0 && preset.TextureStreamingHysteresisMiB >= preset.TextureStreamingBudgetMiB))
        {
            issues.Add(new GraphicsSettingsValidationIssue($"{path}.textureStreamingHysteresisMiB",
                "Texture hysteresis must be 0–65535 MiB and smaller than the enabled texture budget."));
        }
        if (preset.VegetationInstanceBudget is < 0 or > 1048576)
        {
            AddRangeIssue(
                issues,
                $"{path}.vegetationInstanceBudget",
                "Vegetation instance budget",
                "0 and 1048576");
        }

        if (preset.LodBias is < -8 or > 8)
        {
            AddRangeIssue(issues, $"{path}.lodBias", "LOD bias", "-8 and 8");
        }

        if (preset.MaxGiProbeStatesPerSnapshot is < 0 or > 16)
        {
            AddRangeIssue(
                issues,
                $"{path}.maxGiProbeStatesPerSnapshot",
                "Maximum GI probe states per snapshot",
                "0 and 16");
        }
        var contact = preset.ContactShadows;
        ValidateFiniteRange(contact.Strength, 0, 1, $"{path}.contactShadows.strength", "Contact shadow strength", issues);
        ValidateFiniteRange(contact.Distance, 0.01, 1000, $"{path}.contactShadows.distance", "Contact shadow distance", issues);
        ValidateFiniteRange(contact.RayLength, 0.001, 100, $"{path}.contactShadows.rayLength", "Contact ray length", issues);
        ValidateFiniteRange(contact.Steps, 1, 64, $"{path}.contactShadows.steps", "Contact trace steps", issues);
        ValidateFiniteRange(contact.Thickness, 0.001, 10, $"{path}.contactShadows.thickness", "Contact thickness", issues);
        ValidateFiniteRange(contact.Bias, 0, 10, $"{path}.contactShadows.bias", "Contact trace bias", issues);
        if (contact.Bias >= contact.Thickness)
        {
            issues.Add(new GraphicsSettingsValidationIssue($"{path}.contactShadows.bias", "Contact trace bias must be below thickness."));
        }
        ValidateRuntimeGIProbes(
            preset.RuntimeGIProbes,
            $"{path}.runtimeGIProbes",
            issues);
    }

    static void ValidateRuntimeGIProbes(
        RuntimeGIProbesQualitySettings? settings,
        string path,
        ICollection<GraphicsSettingsValidationIssue> issues)
    {
        if (settings is null)
        {
            issues.Add(new GraphicsSettingsValidationIssue(
                path,
                "Runtime GI probe quality settings are required."));
            return;
        }
        if (settings.Version != RuntimeGIProbesQualitySettings.CurrentVersion)
            AddRangeIssue(issues, $"{path}.version", "Runtime GI settings version", "1 and 1");
        if (settings.MaxActiveProbes is < 8 or > 32768)
        {
            issues.Add(new GraphicsSettingsValidationIssue(
                $"{path}.maxActiveProbes",
                "Runtime GI probe capacity must be between 8 and 32768 probes."));
        }
        if (settings.InitialSamplesPerProbe < 16 ||
            settings.InitialSamplesPerProbe > settings.TargetSamplesPerProbe ||
            settings.TargetSamplesPerProbe > 65536)
        {
            issues.Add(new GraphicsSettingsValidationIssue(
                $"{path}.initialSamplesPerProbe",
                "Runtime GI sample thresholds must satisfy 16 <= initial <= target <= 65536."));
        }
        if (settings.WorkerCount is < 1 or > 16)
            AddRangeIssue(issues, $"{path}.workerCount", "Runtime GI worker count", "1 and 16");
        if (settings.MaxDirtyUploadBytesPerFrame <= 0)
            issues.Add(new GraphicsSettingsValidationIssue(
                $"{path}.maxDirtyUploadBytesPerFrame",
                "Runtime GI upload budget must be positive."));
        ValidateFiniteRange(settings.SpacingMultiplier, 0.25, 16.0, $"{path}.spacingMultiplier", "Runtime GI spacing multiplier", issues);
        ValidateFiniteRange(settings.CpuDutyFraction, double.Epsilon, 1.0, $"{path}.cpuDutyFraction", "Runtime GI CPU duty fraction", issues);
        ValidateFiniteRange(settings.CpuBudgetMilliseconds, double.Epsilon, 100.0, $"{path}.cpuBudgetMilliseconds", "Runtime GI CPU budget", issues);
        ValidateFiniteRange(settings.MaxPublicationsPerSecond, double.Epsilon, 60.0, $"{path}.maxPublicationsPerSecond", "Runtime GI publication rate", issues);
        ValidateFiniteRange(settings.InitialPublicationCoverage, double.Epsilon, 1.0, $"{path}.initialPublicationCoverage", "Runtime GI initial publication coverage", issues);
    }

    static void ValidateFiniteRange(
        double value,
        double minimumExclusiveOrInclusive,
        double maximum,
        string path,
        string displayName,
        ICollection<GraphicsSettingsValidationIssue> issues)
    {
        if (!double.IsFinite(value) ||
            value < minimumExclusiveOrInclusive ||
            value > maximum)
        {
            issues.Add(new GraphicsSettingsValidationIssue(
                path,
                $"{displayName} is outside the supported range."));
        }
    }

    static bool IsPowerOfTwoInRange(int value)
        => value is >= 32 and <= 8192 && (value & (value - 1)) == 0;

    static void AddRangeIssue(
        ICollection<GraphicsSettingsValidationIssue> issues,
        string path,
        string displayName,
        string range)
        => issues.Add(new GraphicsSettingsValidationIssue(
            path,
            $"{displayName} must be between {range}."));
}

public sealed record GraphicsSettingsPaths(
    string WorkspaceRoot,
    string CacheDirectory)
{
    public const string ProjectFileName = "ProjectSettings.yaml";
    public const string EditorFileName = "EditorSettings.yaml";

    public string ProjectSettingsPath => Path.Combine(WorkspaceRoot, ProjectFileName);
    public string EditorSettingsPath => Path.Combine(CacheDirectory, EditorFileName);

    public static GraphicsSettingsPaths Create(
        string workspaceRoot,
        string cacheDirectory)
    {
        if (string.IsNullOrWhiteSpace(workspaceRoot))
            throw new ArgumentException("Workspace root is required.", nameof(workspaceRoot));
        if (string.IsNullOrWhiteSpace(cacheDirectory))
            throw new ArgumentException("Cache directory is required.", nameof(cacheDirectory));

        return new GraphicsSettingsPaths(
            NormalizeDirectory(workspaceRoot),
            NormalizeDirectory(cacheDirectory));
    }

    static string NormalizeDirectory(string path)
    {
        var fullPath = Path.GetFullPath(path);
        var root = Path.GetPathRoot(fullPath);
        return string.Equals(fullPath, root, PathComparison)
            ? fullPath
            : fullPath.TrimEnd(
                Path.DirectorySeparatorChar,
                Path.AltDirectorySeparatorChar);
    }

    static StringComparison PathComparison => OperatingSystem.IsWindows()
        ? StringComparison.OrdinalIgnoreCase
        : StringComparison.Ordinal;
}

public enum GraphicsSettingsFileRevisionKind
{
    Missing,
    Readable,
    Unreadable,
}

public readonly record struct GraphicsSettingsFileRevision(
    GraphicsSettingsFileRevisionKind Kind,
    string ContentHash)
{
    public static GraphicsSettingsFileRevision Missing { get; } = new(
        GraphicsSettingsFileRevisionKind.Missing,
        string.Empty);

    public static GraphicsSettingsFileRevision Unreadable { get; } = new(
        GraphicsSettingsFileRevisionKind.Unreadable,
        string.Empty);

    public static GraphicsSettingsFileRevision Readable(string contentHash)
    {
        if (string.IsNullOrWhiteSpace(contentHash))
            throw new ArgumentException(
                "A readable settings revision requires a content hash.",
                nameof(contentHash));
        return new GraphicsSettingsFileRevision(
            GraphicsSettingsFileRevisionKind.Readable,
            contentHash);
    }
}

public sealed record GraphicsSettingsSnapshot(
    GraphicsSettingsPaths Paths,
    long WorkspaceGeneration,
    ProjectSettingsDocument Project,
    WorkspaceEditorSettingsDocument Editor,
    GraphicsSettingsFileRevision ProjectRevision,
    GraphicsSettingsFileRevision EditorRevision,
    IReadOnlyList<string> Diagnostics)
{
    public GraphicsQualityLevel EffectiveQuality =>
        Editor.Graphics.SelectedQuality switch
        {
            EditorQualitySelection.ProjectDefault => Project.Graphics.DefaultQuality,
            EditorQualitySelection.Ultra => GraphicsQualityLevel.Ultra,
            EditorQualitySelection.High => GraphicsQualityLevel.High,
            EditorQualitySelection.Medium => GraphicsQualityLevel.Medium,
            EditorQualitySelection.Low => GraphicsQualityLevel.Low,
            EditorQualitySelection.VeryLow => GraphicsQualityLevel.VeryLow,
            _ => Project.Graphics.DefaultQuality
        };
}

public static class GraphicsSettingsYamlCodec
{
    static readonly GraphicsQualityLevel[] QualityLevels =
        Enum.GetValues<GraphicsQualityLevel>();

    public static string SerializeProject(ProjectSettingsDocument document)
    {
        ThrowIfInvalid(GraphicsSettingsValidator.Validate(document));
        var root = new YamlMappingNode();
        PatchProject(root, document);
        return Save(root);
    }

    public static string SerializeEditor(WorkspaceEditorSettingsDocument document)
    {
        ThrowIfInvalid(GraphicsSettingsValidator.Validate(document));
        var root = new YamlMappingNode();
        PatchEditor(root, document);
        return Save(root);
    }

    internal static ProjectSettingsDocument ParseProject(
        string yaml,
        ICollection<string> diagnostics,
        string source)
    {
        if (!TryLoadRoot(yaml, source, diagnostics, out var root))
            return GraphicsSettingsDefaults.Project;

        var issues = new List<GraphicsSettingsValidationIssue>();
        var version = ReadInt(root, "settingsVersion", "settingsVersion", issues);
        var graphics = ReadMapping(root, "graphics", "graphics", issues);
        var defaultQuality = ReadEnum<GraphicsQualityLevel>(
            graphics,
            "defaultQuality",
            "graphics.defaultQuality",
            issues);
        var presetsNode = ReadMapping(
            graphics,
            "presets",
            "graphics.presets",
            issues);
        var presets = GraphicsSettingsDefaults.Presets;
        foreach (var quality in QualityLevels)
        {
            var preset = ReadPreset(
                presetsNode,
                quality.ToString(),
                $"graphics.presets.{quality}",
                GraphicsSettingsDefaults.Presets.Get(quality),
                issues);
            presets = presets.With(quality, preset);
        }

        var parsed = new ProjectSettingsDocument
        {
            SettingsVersion = version,
            Graphics = new ProjectGraphicsSettings
            {
                DefaultQuality = defaultQuality,
                MaxFramesInFlight = ReadOptionalInt(
                    graphics, "maxFramesInFlight", "graphics.maxFramesInFlight", 2, issues),
                Presets = presets
            }
        };
        issues.AddRange(GraphicsSettingsValidator.Validate(parsed).Issues);
        if (issues.Count == 0)
            return parsed;

        AddDiagnostics(diagnostics, source, issues);
        return GraphicsSettingsDefaults.Project;
    }

    internal static WorkspaceEditorSettingsDocument ParseEditor(
        string yaml,
        ICollection<string> diagnostics,
        string source)
    {
        if (!TryLoadRoot(yaml, source, diagnostics, out var root))
            return GraphicsSettingsDefaults.Editor;

        var issues = new List<GraphicsSettingsValidationIssue>();
        var version = ReadInt(root, "settingsVersion", "settingsVersion", issues);
        var graphics = ReadMapping(root, "graphics", "graphics", issues);
        var parsed = new WorkspaceEditorSettingsDocument
        {
            SettingsVersion = version,
            Graphics = new EditorGraphicsSettings
            {
                SelectedQuality = ReadEnum<EditorQualitySelection>(
                    graphics,
                    "selectedQuality",
                    "graphics.selectedQuality",
                    issues),
                StatsMode = ReadEnum<GraphicsStatsMode>(
                    graphics,
                    "statsMode",
                    "graphics.statsMode",
                    issues),
                RuntimeGIProbesPreviewEnabled = ReadBool(
                    graphics,
                    "runtimeGIProbesPreviewEnabled",
                    "graphics.runtimeGIProbesPreviewEnabled",
                    issues),
                RuntimeGIProbesBudget = ReadEnum<RuntimeGIProbesEditorBudget>(
                    graphics,
                    "runtimeGIProbesBudget",
                    "graphics.runtimeGIProbesBudget",
                    issues),
                RuntimeGIProbesDebugView =
                    ReadEnum<RuntimeGIProbesEditorDebugView>(
                        graphics,
                        "runtimeGIProbesDebugView",
                        "graphics.runtimeGIProbesDebugView",
                        issues)
            }
        };
        issues.AddRange(GraphicsSettingsValidator.Validate(parsed).Issues);
        if (issues.Count == 0)
            return parsed;

        AddDiagnostics(diagnostics, source, issues);
        return GraphicsSettingsDefaults.Editor;
    }

    internal static void PatchProject(
        YamlMappingNode root,
        ProjectSettingsDocument document)
    {
        SetScalar(root, "settingsVersion", document.SettingsVersion);
        var graphics = GetWritableMapping(root, "graphics");
        SetScalar(graphics, "defaultQuality", document.Graphics.DefaultQuality);
        SetScalar(graphics, "maxFramesInFlight", document.Graphics.MaxFramesInFlight);
        var presets = GetWritableMapping(graphics, "presets");
        foreach (var quality in QualityLevels)
        {
            var preset = GetWritableMapping(presets, quality.ToString());
            PatchPreset(preset, document.Graphics.Presets.Get(quality));
        }
    }

    internal static void PatchEditor(
        YamlMappingNode root,
        WorkspaceEditorSettingsDocument document)
    {
        SetScalar(root, "settingsVersion", document.SettingsVersion);
        var graphics = GetWritableMapping(root, "graphics");
        SetScalar(graphics, "selectedQuality", document.Graphics.SelectedQuality);
        SetScalar(graphics, "statsMode", document.Graphics.StatsMode);
        SetScalar(
            graphics,
            "runtimeGIProbesPreviewEnabled",
            document.Graphics.RuntimeGIProbesPreviewEnabled);
        SetScalar(
            graphics,
            "runtimeGIProbesBudget",
            document.Graphics.RuntimeGIProbesBudget);
        SetScalar(
            graphics,
            "runtimeGIProbesDebugView",
            document.Graphics.RuntimeGIProbesDebugView);
    }

    internal static bool TryLoadRoot(
        string yaml,
        string source,
        ICollection<string> diagnostics,
        out YamlMappingNode root)
    {
        try
        {
            var stream = new YamlStream();
            using var reader = new StringReader(yaml);
            stream.Load(reader);
            if (stream.Documents.Count != 1 ||
                stream.Documents[0].RootNode is not YamlMappingNode mapping)
            {
                diagnostics.Add($"{source}: expected one YAML mapping document; using built-in defaults.");
                root = new YamlMappingNode();
                return false;
            }

            root = mapping;
            return true;
        }
        catch (Exception exception)
        {
            diagnostics.Add($"{source}: failed to parse YAML ({exception.Message}); using built-in defaults.");
            root = new YamlMappingNode();
            return false;
        }
    }

    internal static string Save(YamlMappingNode root)
    {
        using var writer = new StringWriter(CultureInfo.InvariantCulture);
        new YamlStream(new YamlDocument(root)).Save(writer, false);
        return writer.ToString();
    }

    static GraphicsQualityPresetSettings ReadPreset(
        YamlMappingNode parent,
        string key,
        string path,
        GraphicsQualityPresetSettings defaults,
        ICollection<GraphicsSettingsValidationIssue> issues)
    {
        var preset = ReadMapping(parent, key, path, issues);
        var limit = preset.Children.ContainsKey("maxResolution")
            ? ReadMapping(preset, "maxResolution", $"{path}.maxResolution", issues)
            : null;
        var budget = ReadOptionalInt(preset, "textureStreamingBudgetMiB",
            $"{path}.textureStreamingBudgetMiB", defaults.TextureStreamingBudgetMiB, issues);
        var hysteresis = budget > 0 && budget <= defaults.TextureStreamingHysteresisMiB
            ? 0 : defaults.TextureStreamingHysteresisMiB;
        return new GraphicsQualityPresetSettings
        {
            ResolutionFactor = ReadDouble(preset, "resolutionFactor", $"{path}.resolutionFactor", issues),
            MaxResolution = limit is null ? default : new GraphicsResolution(
                ReadInt(limit, "width", $"{path}.maxResolution.width", issues),
                ReadInt(limit, "height", $"{path}.maxResolution.height", issues)),
            FpsCap = ReadInt(preset, "fpsCap", $"{path}.fpsCap", issues),
            MsaaSamples = ReadInt(preset, "msaaSamples", $"{path}.msaaSamples", issues),
            ShadowQuality = ReadEnum<GraphicsShadowQuality>(preset, "shadowQuality", $"{path}.shadowQuality", issues),
            ShadowBias = ReadDouble(preset, "shadowBias", $"{path}.shadowBias", issues),
            DistantShadowDistance = preset.Children.ContainsKey(new YamlScalarNode("distantShadowDistance"))
                ? ReadDouble(preset, "distantShadowDistance", $"{path}.distantShadowDistance", issues) : 0,
            ShadowDistance = ReadDouble(preset, "shadowDistance", $"{path}.shadowDistance", issues),
            ShadowCascadeCount = ReadInt(preset, "shadowCascadeCount", $"{path}.shadowCascadeCount", issues),
            ShadowCascadeResolutions = ReadIntSequence(preset, "shadowCascadeResolutions", $"{path}.shadowCascadeResolutions", issues),
            SupportSoftShadows = ReadBool(preset, "supportSoftShadows", $"{path}.supportSoftShadows", issues),
            CloudsResolutionMultiplier = ReadDouble(preset, "cloudsResolutionMultiplier", $"{path}.cloudsResolutionMultiplier", issues),
            CloudsDithering = ReadBool(preset, "cloudsDithering", $"{path}.cloudsDithering", issues),
            SkyResolution = ReadInt(preset, "skyResolution", $"{path}.skyResolution", issues),
            CacheSkyEnvironmentMaps = preset.Children.ContainsKey("cacheSkyEnvironmentMaps") &&
                ReadBool(preset, "cacheSkyEnvironmentMaps", $"{path}.cacheSkyEnvironmentMaps", issues),
            TextureStreamingBudgetMiB = budget,
            TextureStreamingHysteresisMiB = ReadOptionalInt(preset, "textureStreamingHysteresisMiB",
                $"{path}.textureStreamingHysteresisMiB", hysteresis, issues),
            VegetationInstanceBudget = ReadOptionalInt(
                preset,
                "vegetationInstanceBudget",
                $"{path}.vegetationInstanceBudget",
                defaults.VegetationInstanceBudget,
                issues),
            LodBias = ReadInt(preset, "lodBias", $"{path}.lodBias", issues),
            EnableGlobalIllumination = ReadBool(
                preset,
                "enableGlobalIllumination",
                $"{path}.enableGlobalIllumination",
                issues),
            MaxGiProbeStatesPerSnapshot = ReadInt(
                preset,
                "maxGiProbeStatesPerSnapshot",
                $"{path}.maxGiProbeStatesPerSnapshot",
                issues),
            ContactShadows = ReadContactShadows(preset, $"{path}.contactShadows", issues),
            RuntimeGIProbes = ReadRuntimeGIProbes(
                preset,
                $"{path}.runtimeGIProbes",
                issues)
        };
    }

    static ContactShadowSettings ReadContactShadows(
        YamlMappingNode preset,
        string path,
        ICollection<GraphicsSettingsValidationIssue> issues)
    {
        var defaults = new ContactShadowSettings();
        if (!preset.Children.ContainsKey("contactShadows"))
        {
            return defaults;
        }
        var node = ReadMapping(preset, "contactShadows", path, issues);
        double Read(string key, double fallback) =>
            node.Children.ContainsKey(key) ? ReadDouble(node, key, $"{path}.{key}", issues) : fallback;
        return defaults with
        {
            Strength = Read("strength", defaults.Strength),
            Distance = Read("distance", defaults.Distance),
            RayLength = Read("rayLength", defaults.RayLength),
            Steps = ReadOptionalInt(node, "steps", $"{path}.steps", defaults.Steps, issues),
            Thickness = Read("thickness", defaults.Thickness),
            Bias = Read("bias", defaults.Bias)
        };
    }

    static RuntimeGIProbesQualitySettings ReadRuntimeGIProbes(
        YamlMappingNode preset,
        string path,
        ICollection<GraphicsSettingsValidationIssue> issues)
    {
        var runtime = ReadMapping(preset, "runtimeGIProbes", path, issues);
        return new RuntimeGIProbesQualitySettings
        {
            Version = ReadInt(runtime, "version", $"{path}.version", issues),
            Enabled = ReadBool(runtime, "enabled", $"{path}.enabled", issues),
            MaxActiveProbes = ReadInt(runtime, "maxActiveProbes", $"{path}.maxActiveProbes", issues),
            SpacingMultiplier = ReadDouble(runtime, "spacingMultiplier", $"{path}.spacingMultiplier", issues),
            InitialSamplesPerProbe = ReadInt(runtime, "initialSamplesPerProbe", $"{path}.initialSamplesPerProbe", issues),
            TargetSamplesPerProbe = ReadInt(runtime, "targetSamplesPerProbe", $"{path}.targetSamplesPerProbe", issues),
            WorkerCount = ReadInt(runtime, "workerCount", $"{path}.workerCount", issues),
            CpuDutyFraction = ReadDouble(runtime, "cpuDutyFraction", $"{path}.cpuDutyFraction", issues),
            CpuBudgetMilliseconds = ReadDouble(runtime, "cpuBudgetMilliseconds", $"{path}.cpuBudgetMilliseconds", issues),
            MaxPublicationsPerSecond = ReadDouble(runtime, "maxPublicationsPerSecond", $"{path}.maxPublicationsPerSecond", issues),
            InitialPublicationCoverage = ReadDouble(runtime, "initialPublicationCoverage", $"{path}.initialPublicationCoverage", issues),
            MaxDirtyUploadBytesPerFrame = ReadInt(runtime, "maxDirtyUploadBytesPerFrame", $"{path}.maxDirtyUploadBytesPerFrame", issues)
        };
    }

    static void PatchPreset(
        YamlMappingNode preset,
        GraphicsQualityPresetSettings settings)
    {
        SetScalar(preset, "resolutionFactor", settings.ResolutionFactor);
        if (settings.MaxResolution != default || preset.Children.ContainsKey("maxResolution"))
        {
            var limit = GetWritableMapping(preset, "maxResolution");
            SetScalar(limit, "width", settings.MaxResolution.Width);
            SetScalar(limit, "height", settings.MaxResolution.Height);
        }
        SetScalar(preset, "fpsCap", settings.FpsCap);
        SetScalar(preset, "msaaSamples", settings.MsaaSamples);
        SetScalar(preset, "shadowQuality", settings.ShadowQuality);
        SetScalar(preset, "shadowBias", settings.ShadowBias);
        SetScalar(preset, "shadowDistance", settings.ShadowDistance);
        if (settings.DistantShadowDistance != 0 || preset.Children.ContainsKey(new YamlScalarNode("distantShadowDistance")))
        {
            SetScalar(preset, "distantShadowDistance", settings.DistantShadowDistance);
        }
        SetScalar(preset, "shadowCascadeCount", settings.ShadowCascadeCount);
        SetNode(
            preset,
            "shadowCascadeResolutions",
            new YamlSequenceNode(settings.ShadowCascadeResolutions.Select(x =>
                new YamlScalarNode(x.ToString(CultureInfo.InvariantCulture)))));
        SetScalar(preset, "supportSoftShadows", settings.SupportSoftShadows);
        SetScalar(preset, "cloudsResolutionMultiplier", settings.CloudsResolutionMultiplier);
        SetScalar(preset, "cloudsDithering", settings.CloudsDithering);
        SetScalar(preset, "skyResolution", settings.SkyResolution);
        SetScalar(preset, "cacheSkyEnvironmentMaps", settings.CacheSkyEnvironmentMaps);
        SetScalar(preset, "textureStreamingBudgetMiB", settings.TextureStreamingBudgetMiB);
        SetScalar(preset, "textureStreamingHysteresisMiB", settings.TextureStreamingHysteresisMiB);
        SetScalar(preset, "vegetationInstanceBudget", settings.VegetationInstanceBudget);
        SetScalar(preset, "lodBias", settings.LodBias);
        SetScalar(
            preset,
            "enableGlobalIllumination",
            settings.EnableGlobalIllumination);
        SetScalar(
            preset,
            "maxGiProbeStatesPerSnapshot",
            settings.MaxGiProbeStatesPerSnapshot);
        var contact = GetWritableMapping(preset, "contactShadows");
        SetScalar(contact, "strength", settings.ContactShadows.Strength);
        SetScalar(contact, "distance", settings.ContactShadows.Distance);
        SetScalar(contact, "rayLength", settings.ContactShadows.RayLength);
        SetScalar(contact, "steps", settings.ContactShadows.Steps);
        SetScalar(contact, "thickness", settings.ContactShadows.Thickness);
        SetScalar(contact, "bias", settings.ContactShadows.Bias);
        var runtime = GetWritableMapping(preset, "runtimeGIProbes");
        SetScalar(runtime, "version", settings.RuntimeGIProbes.Version);
        SetScalar(runtime, "enabled", settings.RuntimeGIProbes.Enabled);
        SetScalar(runtime, "maxActiveProbes", settings.RuntimeGIProbes.MaxActiveProbes);
        SetScalar(runtime, "spacingMultiplier", settings.RuntimeGIProbes.SpacingMultiplier);
        SetScalar(runtime, "initialSamplesPerProbe", settings.RuntimeGIProbes.InitialSamplesPerProbe);
        SetScalar(runtime, "targetSamplesPerProbe", settings.RuntimeGIProbes.TargetSamplesPerProbe);
        SetScalar(runtime, "workerCount", settings.RuntimeGIProbes.WorkerCount);
        SetScalar(runtime, "cpuDutyFraction", settings.RuntimeGIProbes.CpuDutyFraction);
        SetScalar(runtime, "cpuBudgetMilliseconds", settings.RuntimeGIProbes.CpuBudgetMilliseconds);
        SetScalar(runtime, "maxPublicationsPerSecond", settings.RuntimeGIProbes.MaxPublicationsPerSecond);
        SetScalar(runtime, "initialPublicationCoverage", settings.RuntimeGIProbes.InitialPublicationCoverage);
        SetScalar(runtime, "maxDirtyUploadBytesPerFrame", settings.RuntimeGIProbes.MaxDirtyUploadBytesPerFrame);
    }

    static YamlMappingNode ReadMapping(
        YamlMappingNode? parent,
        string key,
        string path,
        ICollection<GraphicsSettingsValidationIssue> issues)
    {
        if (parent is not null &&
            parent.Children.TryGetValue(new YamlScalarNode(key), out var node) &&
            node is YamlMappingNode mapping)
        {
            return mapping;
        }

        issues.Add(new GraphicsSettingsValidationIssue(path, "A YAML mapping is required."));
        return new YamlMappingNode();
    }

    static string? ReadScalar(
        YamlMappingNode? parent,
        string key,
        string path,
        ICollection<GraphicsSettingsValidationIssue> issues)
    {
        if (parent is not null &&
            parent.Children.TryGetValue(new YamlScalarNode(key), out var node) &&
            node is YamlScalarNode scalar &&
            scalar.Value is not null)
        {
            return scalar.Value;
        }

        issues.Add(new GraphicsSettingsValidationIssue(path, "A scalar value is required."));
        return null;
    }

    static int ReadInt(
        YamlMappingNode? parent,
        string key,
        string path,
        ICollection<GraphicsSettingsValidationIssue> issues)
    {
        var value = ReadScalar(parent, key, path, issues);
        if (value is not null &&
            int.TryParse(value, NumberStyles.Integer, CultureInfo.InvariantCulture, out var parsed))
        {
            return parsed;
        }

        if (value is not null)
            issues.Add(new GraphicsSettingsValidationIssue(path, "An integer value is required."));
        return 0;
    }

    static int ReadOptionalInt(
        YamlMappingNode? parent,
        string key,
        string path,
        int defaultValue,
        ICollection<GraphicsSettingsValidationIssue> issues)
    {
        if (parent is null ||
            !parent.Children.ContainsKey(new YamlScalarNode(key)))
        {
            return defaultValue;
        }
        return ReadInt(parent, key, path, issues);
    }

    static double ReadDouble(
        YamlMappingNode? parent,
        string key,
        string path,
        ICollection<GraphicsSettingsValidationIssue> issues)
    {
        var value = ReadScalar(parent, key, path, issues);
        if (value is not null &&
            double.TryParse(value, NumberStyles.Float, CultureInfo.InvariantCulture, out var parsed))
        {
            return parsed;
        }

        if (value is not null)
            issues.Add(new GraphicsSettingsValidationIssue(path, "A finite number is required."));
        return 0;
    }

    static bool ReadBool(
        YamlMappingNode? parent,
        string key,
        string path,
        ICollection<GraphicsSettingsValidationIssue> issues)
    {
        var value = ReadScalar(parent, key, path, issues);
        if (value is not null && bool.TryParse(value, out var parsed))
            return parsed;

        if (value is not null)
            issues.Add(new GraphicsSettingsValidationIssue(path, "A boolean value is required."));
        return false;
    }

    static T ReadEnum<T>(
        YamlMappingNode? parent,
        string key,
        string path,
        ICollection<GraphicsSettingsValidationIssue> issues)
        where T : struct, Enum
    {
        var value = ReadScalar(parent, key, path, issues);
        if (value is not null &&
            Enum.TryParse<T>(value, ignoreCase: false, out var parsed) &&
            Enum.IsDefined(parsed))
        {
            return parsed;
        }

        if (value is not null)
            issues.Add(new GraphicsSettingsValidationIssue(path, $"'{value}' is not a supported value."));
        return default;
    }

    static IReadOnlyList<int> ReadIntSequence(
        YamlMappingNode? parent,
        string key,
        string path,
        ICollection<GraphicsSettingsValidationIssue> issues)
    {
        if (parent is null ||
            !parent.Children.TryGetValue(new YamlScalarNode(key), out var node) ||
            node is not YamlSequenceNode sequence)
        {
            issues.Add(new GraphicsSettingsValidationIssue(path, "A sequence of integer values is required."));
            return [];
        }

        var values = new List<int>();
        for (var index = 0; index < sequence.Children.Count; ++index)
        {
            if (sequence.Children[index] is YamlScalarNode scalar &&
                int.TryParse(scalar.Value, NumberStyles.Integer, CultureInfo.InvariantCulture, out var parsed))
            {
                values.Add(parsed);
            }
            else
            {
                issues.Add(new GraphicsSettingsValidationIssue(
                    $"{path}[{index}]",
                    "An integer value is required."));
            }
        }

        return values;
    }

    static YamlMappingNode GetWritableMapping(
        YamlMappingNode parent,
        string key)
    {
        var yamlKey = new YamlScalarNode(key);
        // YAML aliases share node instances. Detach each mapping we patch so
        // editing one preset cannot overwrite another preset or its nested settings.
        var created = parent.Children.TryGetValue(yamlKey, out var existing) &&
            existing is YamlMappingNode mapping
                ? new YamlMappingNode(mapping.Children) { Style = mapping.Style, Tag = mapping.Tag }
                : new YamlMappingNode();
        parent.Children[yamlKey] = created;
        return created;
    }

    static void SetScalar<T>(YamlMappingNode parent, string key, T value)
    {
        var text = value switch
        {
            bool boolean => boolean ? "true" : "false",
            double number => number.ToString("0.####", CultureInfo.InvariantCulture),
            float number => number.ToString("0.####", CultureInfo.InvariantCulture),
            IFormattable formattable => formattable.ToString(null, CultureInfo.InvariantCulture),
            _ => value?.ToString() ?? string.Empty
        };
        SetNode(parent, key, new YamlScalarNode(text));
    }

    static void SetNode(YamlMappingNode parent, string key, YamlNode value)
        => parent.Children[new YamlScalarNode(key)] = value;

    static void AddDiagnostics(
        ICollection<string> diagnostics,
        string source,
        IEnumerable<GraphicsSettingsValidationIssue> issues)
    {
        foreach (var issue in issues.Distinct())
            diagnostics.Add($"{source}: {issue.Path}: {issue.Message} Using built-in defaults.");
    }

    static void ThrowIfInvalid(GraphicsSettingsValidationResult validation)
    {
        if (validation.IsValid)
            return;

        throw new InvalidOperationException(string.Join(
            Environment.NewLine,
            validation.Issues.Select(issue => $"{issue.Path}: {issue.Message}")));
    }
}
