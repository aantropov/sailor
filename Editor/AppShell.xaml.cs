using SailorEditor.Commands;
#if MACCATALYST
using SailorEditor.Platforms.MacCatalyst;
#endif
using SailorEditor.Services;
using SailorEditor.Shell;
using SailorEditor.Styles;
using SailorEditor.Workspace;

namespace SailorEditor
{
    public partial class AppShell : Microsoft.Maui.Controls.Shell
    {
        readonly EditorShellHost _shellHost;
        readonly WorkspaceUiService _workspaceUi;
#if WINDOWS
        Page? menuPage;

        public void AttachMenus(Page page)
        {
            menuPage = page;
            BuildMenus();
        }
#endif

        public AppShell()
        {
            _shellHost = MauiProgram.GetService<EditorShellHost>();
            _workspaceUi = MauiProgram.GetService<WorkspaceUiService>();
            InitializeComponent();
            Title = "Engine Mode";
            _workspaceUi.ProjectionChanged += OnWorkspaceProjectionChanged;
            UpdateWindowTitle();
            BuildMenus();
        }

        internal void Detach()
        {
            _workspaceUi.ProjectionChanged -= OnWorkspaceProjectionChanged;
            (CurrentPage as MainPage)?.Detach();
        }

        void OnWorkspaceProjectionChanged(object? sender, EventArgs e)
        {
            MainThread.BeginInvokeOnMainThread(() =>
            {
                UpdateWindowTitle();
#if !MACCATALYST
                BuildMenus();
#endif
            });
        }

        void BuildMenus()
        {
            // Windows presents menus from the active ContentPage, not its Shell.
#if WINDOWS
            if (menuPage is null)
                return;
            var menus = menuPage.MenuBarItems;
#else
            var menus = MenuBarItems;
#endif
            menus.Clear();

            var history = MauiProgram.GetService<ICommandHistoryService>();

            var file = new MenuBarItem { Text = "File" };
#if !MACCATALYST
            file.Add(CreateWorkspaceMenuItem("New Workspace...", () => _workspaceUi.NewWorkspaceAsync()));
            file.Add(CreateWorkspaceMenuItem("Open Workspace...", () => _workspaceUi.OpenWorkspaceAsync()));
            file.Add(CreateWorkspaceMenuItem("Save Workspace", () => _workspaceUi.SaveWorkspaceAsync()));
            file.Add(BuildRecentWorkspacesMenu());
            file.Add(new MenuFlyoutSeparator());
            file.Add(CreateWorkspaceMenuItem("New Scene", () => MauiProgram.GetService<EditorToolbarActions>().NewSceneAsync()));
            file.Add(CreateWorkspaceMenuItem("Save Scene", () => MauiProgram.GetService<EditorToolbarActions>().SaveAsync()));
            file.Add(CreateWorkspaceMenuItem("Reload Assets", () => MauiProgram.GetService<EngineService>().RequestAssetReloadAsync()));
            file.Add(new MenuFlyoutSeparator());
#endif
            file.Add(new MenuFlyoutItem { Text = "Undo", Command = new Command(async () => await history.UndoAsync(new CommandOrigin(CommandOriginKind.Menu, "Undo"))) });
            file.Add(new MenuFlyoutItem { Text = "Redo", Command = new Command(async () => await history.RedoAsync(new CommandOrigin(CommandOriginKind.Menu, "Redo"))) });
            file.Add(new MenuFlyoutSeparator());
            file.Add(new MenuFlyoutItem { Text = "Save Layout", Command = new Command(async () => await _shellHost.SaveLayoutAsync()) });
            file.Add(new MenuFlyoutItem { Text = "Reset Layout", Command = new Command(async () => await _shellHost.ResetLayoutAsync()) });
            file.Add(new MenuFlyoutSeparator());
            file.Add(new MenuFlyoutItem { Text = "Exit", Command = new Command(() => Application.Current?.Quit()) });

#if !MACCATALYST
            var build = new MenuBarItem { Text = "Build" };
            build.Add(CreateWorkspaceMenuItem("Build Game…", () => MauiProgram.GetService<GameBuildWindowService>().ShowAsync()));
            build.Add(new MenuFlyoutSeparator());
            build.Add(CreateWorkspaceMenuItem("Compile", () => _workspaceUi.CompileWorkspaceAsync()));
            build.Add(CreateWorkspaceMenuItem("Reconfigure", () => _workspaceUi.ReconfigureWorkspaceAsync()));
            build.Add(new MenuFlyoutSeparator());
            build.Add(CreateWorkspaceMenuItem("Clear Cache", () => _workspaceUi.ClearWorkspaceCacheAsync()));
            build.Add(CreateWorkspaceMenuItem("Rerun Engine", async () =>
            {
                await _workspaceUi.RestartEngineAsync();
            }));
#endif

            var window = new MenuBarItem { Text = "Window" };
            foreach (var panel in MauiProgram.GetService<Panels.PanelRegistry>().GetAllDescriptors().OrderBy(x => x.Title))
            {
                window.Add(new MenuFlyoutItem
                {
                    Text = panel.Title,
                    Command = new Command(async () => await _shellHost.OpenPanelAsync(panel.TypeId))
                });
            }

            var preferences = new MenuBarItem { Text = "Preferences" };
            preferences.Add(CreateWorkspaceMenuItem("Settings", () => MauiProgram.GetService<EditorToolbarActions>().OpenSettingsAsync()));
            preferences.Add(new MenuFlyoutItem { Text = "Light Theme", Command = new Command(() => ChangeTheme("LightThemeStyle")) });
            preferences.Add(new MenuFlyoutItem { Text = "Dark Theme", Command = new Command(() => ChangeTheme("DarkThemeStyle")) });

            menus.Add(file);
#if !MACCATALYST
            menus.Add(build);
#endif
#if !MACCATALYST
            var tools = new MenuBarItem { Text = "Tools" };
            tools.Add(CreateWorkspaceMenuItem("Prepare World Chunks…",
                () => MauiProgram.GetService<WorldChunksWindowService>().ShowAsync()));
            menus.Add(tools);
#endif
            menus.Add(window);
            menus.Add(preferences);
#if WINDOWS
            // The hidden Shell navigation bar also hides MAUI's menu presenter.
            // Host the same menu actions in a persistent native Windows menu bar.
            if (menuPage is MainPage mainPage)
                mainPage.UpdateMenus();
#endif
        }

        MenuFlyoutSubItem BuildRecentWorkspacesMenu()
        {
            var recent = new MenuFlyoutSubItem { Text = "Recent Workspaces" };
            if (_workspaceUi.Projection.RecentWorkspaces.Count == 0)
            {
                recent.Add(new MenuFlyoutItem { Text = "No recent workspaces", IsEnabled = false });
                return recent;
            }

            foreach (var workspace in _workspaceUi.Projection.RecentWorkspaces)
            {
                var manifestPath = workspace.ManifestPath;
                recent.Add(CreateWorkspaceMenuItem(
                    $"{workspace.Name} - {workspace.DisplayPath}",
                    () => _workspaceUi.OpenWorkspaceAsync(manifestPath)));
            }

            return recent;
        }

        MenuFlyoutItem CreateWorkspaceMenuItem(string text, Func<Task> action)
        {
            var item = new MenuFlyoutItem { Text = text };
            item.Clicked += async (_, _) => await RunWorkspaceMenuActionAsync(action);
            return item;
        }

        async Task RunWorkspaceMenuActionAsync(Func<Task> action)
        {
            try
            {
                await MainThread.InvokeOnMainThreadAsync(action);
            }
            catch (Exception ex)
            {
                await DisplayAlert("Workspace", ex.Message, "OK");
            }
        }

        static void ChangeTheme(string theme)
        {
            var mergedDictionaries = Application.Current!.Resources.MergedDictionaries;
            mergedDictionaries.Clear();
            mergedDictionaries.Add(theme == "LightThemeStyle" ? new LightThemeStyle() : new DarkThemeStyle());
        }

        void UpdateWindowTitle()
        {
            var title = BuildWindowTitle(_workspaceUi.Projection);
            Title = title;
            if (Window is { } window)
            {
                window.Title = title;
            }
#if MACCATALYST
            MacCatalystWindowChrome.SetTitle(title);
#endif
        }

        static string BuildWindowTitle(WorkspaceUiProjection projection)
            => projection.WindowTitle;
    }
}
