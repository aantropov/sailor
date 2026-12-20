#if LINUX
using Microsoft.Maui.Platforms.Linux.Gtk4.Hosting;
using SailorEditor.Platforms.Linux;
using Microsoft.Maui.Platforms.Linux.Gtk4.Essentials.Hosting;
#endif
using SailorEditor.Views;
using Microsoft.Extensions.Logging;
using SailorEditor.Helpers;
using SailorEditor.Services;
using CommunityToolkit.Maui;
using SailorEditor.Controls;
using SailorEditor.Panels;
using SailorEditor.Shell;
using SailorEditor.State;
using SailorEditor.Commands;
using SailorEditor.History;
using SailorEditor.Content;
using SailorEditor.Settings;
using SailorEditor.AI;
using SailorEditor.Workspace;
using SailorEditor.Workflow;
using SailorEditor.Mcp;
#if MACCATALYST
using SailorEditor.Platforms.MacCatalyst;
#elif WINDOWS
using SailorEditor.Platforms.Windows;
#endif

namespace SailorEditor
{
    public static class MauiProgram
    {
        static IServiceProvider serviceProvider;
        public static TService GetService<TService>() => serviceProvider.GetService<TService>();
        public static MauiApp CreateMauiApp()
        {
#if LINUX
            GtkGestures.Configure();
            LinuxBorderHandler.Configure();
            LinuxEntryHandler.Configure();
            LinuxEditorHandler.Configure();
#endif
            var builder = MauiApp.CreateBuilder();
            builder
                #if LINUX
                .UseMauiAppLinuxGtk4<App>()
                .AddLinuxGtk4Essentials()
#else
                .UseMauiApp<App>()
#endif
                .UseMauiCommunityToolkit()
#if MACCATALYST || WINDOWS || LINUX
                .ConfigureMauiHandlers(handlers =>
                {
                    handlers.AddHandler<NativeSceneViewport, NativeSceneViewportHandler>();
#if LINUX
                    handlers.AddHandler<Border, LinuxBorderHandler>();
                    handlers.AddHandler<Entry, LinuxEntryHandler>();
                    handlers.AddHandler<Microsoft.Maui.Controls.Editor, LinuxEditorHandler>();
#endif
#if WINDOWS
                    handlers.AddHandler<WindowsMenuBarView, WindowsMenuBarHandler>();
#endif
                })
#endif
                .ConfigureFonts(fonts =>
                {
                    fonts.AddFont("OpenSans-Regular.ttf", "OpenSansRegular");
                    fonts.AddFont("OpenSans-Semibold.ttf", "OpenSansSemibold");
                });

            builder.Services.AddSingleton<AssetsService>();
            builder.Services.AddSingleton<ProjectContentStore>();
            builder.Services.AddSingleton<SelectionService>();
            builder.Services.AddSingleton<WorldService>();
            builder.Services.AddSingleton<HierarchyProjectionService>();
            builder.Services.AddSingleton<InspectorProjectionService>();
            builder.Services.AddSingleton<InspectorPendingEditCoordinator>();
            builder.Services.AddSingleton<EngineService>();
            builder.Services.AddSingleton<EditorToolbarActions>();
            builder.Services.AddSingleton<EditorContextMenuService>();
            builder.Services.AddSingleton<ComponentClipboardService>();
            builder.Services.AddSingleton<GameObjectClipboardService>();
            builder.Services.AddSingleton<AssetFingerprintService>();
            builder.Services.AddSingleton<WorkspaceManifestSerializer>();
            builder.Services.AddSingleton<WorkspaceGeneratedProjectStateService>();
            builder.Services.AddSingleton<WorkspaceProjectGenerator>();
            builder.Services.AddSingleton<WorkspaceTemplateService>();
            builder.Services.AddSingleton(_ => new RecentWorkspaceStore());
            builder.Services.AddSingleton<WorkspaceLifecycleService>();
            builder.Services.AddSingleton<WorkspaceActivationOperations>();
            builder.Services.AddSingleton<IWorkspaceActivationOperations>(sp => sp.GetRequiredService<WorkspaceActivationOperations>());
            builder.Services.AddSingleton<WorkspaceActivationCoordinator>();
            builder.Services.AddSingleton<WorkspaceUiService>();
            builder.Services.AddSingleton<PanelRegistry>();
            builder.Services.AddSingleton<ShellState>();
            builder.Services.AddSingleton<IUndoRedoHistory, InMemoryUndoRedoHistory>();
            builder.Services.AddSingleton<IActionContextProvider, EditorActionContextProvider>();
            builder.Services.AddSingleton<EditorCommandDispatcher>();
            builder.Services.AddSingleton<ICommandDispatcher>(sp => sp.GetRequiredService<EditorCommandDispatcher>());
            builder.Services.AddSingleton<ICommandHistoryService>(sp => sp.GetRequiredService<EditorCommandDispatcher>());
            builder.Services.AddSingleton<ITransactionScopeFactory>(sp => sp.GetRequiredService<EditorCommandDispatcher>());
            builder.Services.AddSingleton<IEditorShellLayoutStore, YamlEditorShellLayoutStore>();
            builder.Services.AddSingleton(sp => new UnifiedSettingsStore(EditorSettingsCatalog.Definitions));
            builder.Services.AddSingleton<EditorSettingsPersistenceStore>();
            builder.Services.AddSingleton(sp =>
            {
                var engineService = sp.GetRequiredService<EngineService>();
                var activationCoordinator = sp.GetRequiredService<WorkspaceActivationCoordinator>();
                var workspaceUiService = sp.GetRequiredService<WorkspaceUiService>();
                return new GraphicsSettingsService(
                    () =>
                    {
                        var launchContext = engineService.GetLaunchContext();
                        return GraphicsSettingsPaths.Create(
                            launchContext.WorkspaceRoot,
                            launchContext.CacheDirectory);
                    },
                    restartEngineAsync: null,
                    applyStatsModeAsync: null,
                    workspaceGenerationProvider: () =>
                        activationCoordinator.State.Generation,
                    serializeWorkspaceMutationAsync: (operation, cancellationToken) =>
                        activationCoordinator.RunSerializedAsync(
                            operation,
                            cancellationToken),
                    restartEngineForGenerationAsync: (generation, cancellationToken) =>
                        workspaceUiService.RestartEngineForGenerationAsync(
                            generation,
                            cancellationToken),
                    applyStatsModeForGenerationAsync: async (mode, generation, cancellationToken) =>
                    {
                        var applied = false;
                        await activationCoordinator.RunSerializedAsync(
                            async token =>
                            {
                                if (activationCoordinator.State.Generation != generation)
                                    return;
                                applied = await engineService
                                    .SetEditorStatsModeAsync(mode, token)
                                    .ConfigureAwait(false);
                            },
                            cancellationToken).ConfigureAwait(false);
                        return applied;
                    });
            });
            builder.Services.AddSingleton<EditorShellHost>();
            builder.Services.AddSingleton<IAIAgentInstructionsProvider, MarkdownAIAgentInstructionsProvider>();
            builder.Services.AddSingleton<IAIEditorContextProvider, EditorAIContextProvider>();
            builder.Services.AddSingleton<IAIActionPlanner, HeuristicAIActionPlanner>();
            builder.Services.AddSingleton<AIOperatorService>();
            builder.Services.AddSingleton<McpEndpointDiscovery>();
            builder.Services.AddSingleton<IEditorThreadDispatcher, MauiEditorThreadDispatcher>();
            builder.Services.AddSingleton<McpEditorTools>();
            builder.Services.AddSingleton<McpSceneSnapshotBuilder>();
            builder.Services.AddSingleton<McpSceneBatchExecutor>();
            builder.Services.AddSingleton<McpLandscapeOperations>();
            builder.Services.AddSingleton<McpAssetOperations>();
            builder.Services.AddSingleton<McpWorkspaceOperations>();
            builder.Services.AddSingleton<McpCSharpEvaluator>();
            builder.Services.AddSingleton<IWorkspaceProcessRunner, WorkspaceProcessRunner>();
            builder.Services.AddSingleton<GameBuildService>();
            builder.Services.AddSingleton<GameBuildWindowService>();
            builder.Services.AddSingleton(new WorldChunkPreparationService(WorldChunkPreparationService.SimplifyNative));
            builder.Services.AddSingleton<WorldChunksWindowService>();
            builder.Services.AddSingleton(services =>
            {
                var root = services.GetRequiredService<EngineService>().EngineWorkingDirectory;
                var sdk = File.Exists(Path.Combine(root, "lib", "cmake", "Sailor", "SailorConfig.cmake"))
                    ? root
                    : Path.GetFullPath(Path.Combine(AppContext.BaseDirectory,
                        OperatingSystem.IsMacCatalyst() ? "../Resources/EngineSDK" : "EngineSDK"));
                return new WorkspaceBuildService(
                    services.GetRequiredService<WorkspaceLifecycleService>(),
                    services.GetRequiredService<IWorkspaceProcessRunner>(), root, sdk);
            });
            builder.Services.AddSingleton<WorkspaceCacheService>();
            builder.Services.AddSingleton<McpEditorHostService>();
            builder.Services.AddTransient<MainPage>();
            builder.Services.AddTransient<ContentFolderView>();

#if DEBUG
            builder.Logging.AddDebug();
#endif

            // We need that to pass DI into Views
            var app = builder.Build();
            serviceProvider = app.Services;
            return app;
        }
    }
}
