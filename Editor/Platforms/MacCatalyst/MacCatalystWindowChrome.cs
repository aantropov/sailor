using CoreFoundation;
using UIKit;

namespace SailorEditor.Platforms.MacCatalyst
{
    public static class MacCatalystWindowChrome
    {
        static string currentTitle = "Engine Mode";

        public static void SetTitle(string title)
        {
            currentTitle = string.IsNullOrWhiteSpace(title) ? "Engine Mode" : title;
            DispatchQueue.MainQueue.DispatchAsync(Apply);
            _ = ApplyLater(100);
            _ = ApplyLater(350);
        }

        static async Task ApplyLater(int delayMs)
        {
            await Task.Delay(delayMs);
            Microsoft.Maui.ApplicationModel.MainThread.BeginInvokeOnMainThread(Apply);
        }

        static void Apply()
        {
            var window = Application.Current?.Windows.FirstOrDefault(candidate => candidate.Page is AppShell);
            if (window is null)
            {
                return;
            }

            window.Title = currentTitle;
            if (window.Handler?.PlatformView is UIWindow { WindowScene: { } scene } && scene.Titlebar is { } titlebar)
            {
                scene.Title = currentTitle;
                titlebar.TitleVisibility = UITitlebarTitleVisibility.Visible;
                titlebar.Toolbar = null;
            }
        }
    }
}
