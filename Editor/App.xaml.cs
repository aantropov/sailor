#if MACCATALYST
using SailorEditor.Platforms.MacCatalyst;
#endif
using SailorEditor.Mcp;

[assembly: XamlCompilation(XamlCompilationOptions.Compile)]

namespace SailorEditor
{
    public partial class App : Application
    {
        public App()
        {
            InitializeComponent();
        }

        protected override Window CreateWindow(IActivationState state)
        {
#if MACCATALYST
            // Catalyst can restore a tool scene after its workspace and MAUI window are gone.
            // OpenWindow already supplies the page for live requests.
            if (Windows.Any(candidate => candidate.Page is AppShell))
            {
                var restored = new Window(new ContentPage());
                restored.Created += (_, _) => restored.Dispatcher.Dispatch(() => CloseWindow(restored));
                return restored;
            }
#endif
            var shell = new AppShell();
            var window = new Window(shell);
            window.MinimumWidth = 1024;
            window.MinimumHeight = 768;
            window.Title = "Engine Mode";
#if LINUX
            window.Width = 1440;
            window.Height = 900;
#endif
            window.Destroying += async (_, _) =>
            {
                shell.Detach();
                if (Windows.FirstOrDefault(other => other.Page is Views.WorldChunksPage) is { } tool)
                {
                    CloseWindow(tool);
                }
                await MauiProgram.GetService<McpEditorHostService>().StopAsync();
            };
#if MACCATALYST
            MacCatalystWindowChrome.SetTitle(window.Title);
#endif

            return window;
        }
    }
}
