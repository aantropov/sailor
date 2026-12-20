#nullable enable

using SailorEditor.Workflow;

namespace SailorEditor.Controls;

public sealed class TreeFilterBar : VerticalStackLayout
{
    readonly SearchBar search = new() { FontSize = 13, Margin = new Thickness(0, 2) };
    readonly Label status = new() { FontSize = 12, Margin = new Thickness(8, 0, 8, 3), IsVisible = false };
    int revision;

    public TreeFilter Filter { get; private set; } = new(null);
    public event Action? Changed;

    public string Placeholder
    {
        get => search.Placeholder ?? string.Empty;
        set => search.Placeholder = value;
    }

    public TreeFilterBar()
    {
        Children.Add(search);
        Children.Add(status);
        search.TextChanged += OnTextChanged;
    }

    async void OnTextChanged(object? sender, TextChangedEventArgs args)
    {
        int current = ++revision;
        if (!string.IsNullOrWhiteSpace(args.NewTextValue))
        {
            await Task.Delay(160);
            if (current != revision)
            {
                return;
            }
        }

        Filter = new TreeFilter(args.NewTextValue);
        Changed?.Invoke();
    }

    public void ClearQuery() => search.Text = string.Empty;

    public void ShowStatus(string? message)
    {
        status.Text = Filter.Error ?? message;
        status.IsVisible = !string.IsNullOrEmpty(status.Text);
    }
}
