#nullable enable

using SailorEditor.Workflow;

namespace SailorEditor.Controls;

public sealed class TreeFilterBar : VerticalStackLayout
{
    readonly SearchBar search = new() { FontSize = 13, Margin = new Thickness(0, 2) };
    readonly Label status = new() { FontSize = 12, Margin = new Thickness(8, 0, 8, 3), IsVisible = false };
    int revision;
    string applied = string.Empty;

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
        search.SearchButtonPressed += (_, _) =>
        {
            ++revision;
            Apply(search.Text);
        };
        search.TextChanged += OnTextChanged;
        Unloaded += (_, _) => ++revision;
    }

    async void OnTextChanged(object? sender, TextChangedEventArgs args)
    {
        var current = ++revision;
        if (!string.IsNullOrEmpty(args.NewTextValue))
        {
            await Task.Delay(90);
        }
        if (current == revision)
        {
            Apply(args.NewTextValue);
        }
    }

    void Apply(string? text)
    {
        var query = string.IsNullOrWhiteSpace(text) ? string.Empty : text;
        if (query == applied && Filter.Error is null)
        {
            return;
        }
        applied = query;
        Filter = new TreeFilter(query);
        Changed?.Invoke();
    }

    public void ClearQuery() => search.Text = string.Empty;

    public void ShowStatus(string? message)
    {
        status.Text = Filter.Error ?? message;
        status.IsVisible = !string.IsNullOrEmpty(status.Text);
    }
}
