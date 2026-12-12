#nullable enable

using SailorEditor.Views;
using SailorEditor.Workspace;

namespace SailorEditor.Services;

internal sealed class WorldChunksWindowService(EngineService engine, WorldService worlds,
    WorkspaceUiService workspace, WorldChunkPreparationService preparation)
{
    Window? _window;

    public Task ShowAsync() => MainThread.InvokeOnMainThreadAsync(() =>
    {
        var app = Application.Current!;
        if (_window is not null)
        {
            app.ActivateWindow(_window);
            return;
        }
        var context = engine.GetLaunchContext();
        var epoch = worlds.WorkspaceEpoch;
        var current = worlds.CurrentWorldAsset?.Asset?.FullName;
        string? relative = current is not null && WorkspacePathPolicy.IsInsideRoot(context.ContentDirectory, current)
            ? Path.GetRelativePath(context.ContentDirectory, current).Replace('\\', '/') : null;
        var page = new WorldChunksPage(context.ContentDirectory, engine.EngineContentDirectory, relative, preparation);
        var window = new Window(page) { Title = page.Title, MinimumWidth = 710, MinimumHeight = 560 };
#if MACCATALYST
        // Catalyst inherits the editor's content frame until the new scene is active.
        window.Activated += SetInitialSize;
        void SetInitialSize(object? sender, EventArgs args)
        {
            window.Activated -= SetInitialSize;
            window.Dispatcher.Dispatch(() =>
            {
                if (_window != window)
                {
                    return;
                }
                window.Width = 800;
                window.Height = 630;
            });
        }
#else
        window.Width = 860;
        window.Height = 760;
#endif
        void OnWorkspaceChanged(object? sender, EventArgs args)
        {
            if (worlds.WorkspaceEpoch != epoch && _window == window)
            {
                app.CloseWindow(window);
            }
        }
        window.Destroying += async (_, _) =>
        {
            workspace.ProjectionChanged -= OnWorkspaceChanged;
            if (_window == window)
            {
                _window = null;
            }
            await page.CancelAsync();
        };
        _window = window;
        workspace.ProjectionChanged += OnWorkspaceChanged;
        try
        {
            app.OpenWindow(window);
        }
        catch
        {
            workspace.ProjectionChanged -= OnWorkspaceChanged;
            _window = null;
            throw;
        }
    });
}
