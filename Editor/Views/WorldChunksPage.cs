#nullable enable

using System.Globalization;
using CommunityToolkit.Maui.Storage;
using RoundRectangle = Microsoft.Maui.Controls.Shapes.RoundRectangle;
using SailorEditor.Services;
using SailorEditor.Workspace;

namespace SailorEditor.Views;

internal sealed class WorldChunksPage : ContentPage
{
    readonly string _content;
    readonly string _engineContent;
    readonly WorldChunkPreparationService _preparation;
    readonly Grid _form = new();
    readonly Grid _progressLayer = new() { IsVisible = false };
    readonly Label _result = new()
    {
        Text = "Paths are relative to Content. Preparation uses the saved world.",
        FontSize = 13, LineBreakMode = LineBreakMode.WordWrap, VerticalOptions = LayoutOptions.Center,
        AutomationId = "WorldChunksResult",
    };
    readonly Label _stage = new() { FontSize = 14, AutomationId = "WorldChunksProgressStage" };
    readonly Label _percent = new() { FontSize = 13, HorizontalOptions = LayoutOptions.End };
    readonly ProgressBar _progress = new() { HeightRequest = 6, AutomationId = "WorldChunksProgress" };
    readonly Button _cancel = Action("Cancel", "CancelWorldChunks");
    readonly Button _open = Action("Open world", "OpenStreamedWorld");
    string? _preparedWorld;
    readonly Entry _world;
    readonly Entry _output;
    readonly Entry _reuse;
    readonly Entry _cell;
    readonly Entry _ratio;
    readonly Entry _error;
    readonly Entry _farRatio;
    readonly Entry _farError;
    readonly CheckBox _gridStreaming;
    readonly Entry _fullDistance;
    readonly Entry _switchDistance;
    readonly Entry _proxyDistance;
    readonly Entry _hysteresis;
    readonly Entry _concurrent;
    readonly Entry _publications;
    readonly Entry _instances;
    readonly Entry _prefixes;
    readonly CheckBox _rayTracing;
    readonly Dictionary<string, CheckBox> _queues = [];
    CancellationTokenSource? _cancellation;
    Task? _operation;

    public WorldChunksPage(string content, string engineContent, string? currentWorld, WorldChunkPreparationService preparation)
    {
        _content = content;
        _engineContent = engineContent;
        _preparation = preparation;
        Title = "Prepare World Chunks";
        AutomationId = "WorldChunksSettings";
        var defaults = new WorldChunkOptions();
        _world = Input("Source world", currentWorld ?? "", "Select a saved .world file");
        _output = Input("Output directory", NextOutput(defaults.Output), "New directory inside Content");
        _reuse = Input("Reuse geometry from", "", "Previous output directory (optional)");
        var paths = Section("Source and output",
            PathRow("Source world", _world, "BrowseSourceWorld"),
            PathRow("Output directory", _output, "BrowseChunkOutput"),
            PathRow("Reuse geometry from", _reuse, "BrowseChunkReuse"));

        _cell = Number("Cell size", defaults.CellSize);
        _ratio = Number("Near HLOD triangle ratio", defaults.Ratio * 100);
        _error = Number("Near HLOD error", defaults.Error * 100);
        _farRatio = Number("Far HLOD triangle ratio", defaults.FarRatio * 100);
        _farError = Number("Far HLOD error", defaults.FarError * 100);
        _rayTracing = Checkbox("Keep CPU geometry and BLAS");
        var geometry = Section("Chunk geometry",
            Setting("Cell size (m)", _cell), Setting("Near triangles (%)", _ratio),
            Setting("Near error (%)", _error), Setting("Far triangles (%)", _farRatio),
            Setting("Far error (%)", _farError), Toggle("Keep CPU geometry and BLAS", _rayTracing));

        _fullDistance = Number("Full-detail distance", defaults.FullDistance);
        _switchDistance = Number("Far HLOD switch distance", defaults.ProxySwitchDistance);
        _proxyDistance = Number("Unload distance", defaults.ProxyDistance);
        _hysteresis = Number("Distance hysteresis", defaults.Hysteresis);
        _concurrent = Number("Concurrent chunk loads", defaults.MaxConcurrentLoads);
        _publications = Number("Publications per frame", defaults.MaxPublicationsPerFrame);
        _gridStreaming = Checkbox("Grid streaming");
        _gridStreaming.CheckedChanged += (_, e) =>
        {
            _fullDistance.IsEnabled = _switchDistance.IsEnabled = _proxyDistance.IsEnabled = !e.Value;
        };
        _gridStreaming.IsChecked = defaults.UseGridStreaming;
        var streaming = Section("Streaming",
            Toggle("3×3 full, 5×5 with far HLOD", _gridStreaming),
            Setting("Full detail (m)", _fullDistance), Setting("Far HLOD from (m)", _switchDistance),
            Setting("Unload after (m)", _proxyDistance), Setting("Hysteresis (m)", _hysteresis),
            Setting("Concurrent loads", _concurrent), Setting("Publications per frame", _publications));

        _instances = Number("Minimum repetitions", defaults.PreserveInstancingMinCount);
        _prefixes = Input("Resident object-name prefixes", "", "Comma-separated prefixes");
        var queues = new HorizontalStackLayout { Spacing = 12 };
        foreach (string name in new[] { "Opaque", "Masked", "Transparent" })
        {
            var check = Checkbox(name);
            _queues.Add(name, check);
            queues.Add(Toggle(name, check));
        }
        _instances.WidthRequest = 88;
        var threshold = new HorizontalStackLayout { Spacing = 12 };
        threshold.Add(_instances);
        threshold.Add(new Label { Text = "0 disables automatic preservation", FontSize = 13,
            Opacity = .78, VerticalOptions = LayoutOptions.Center });
        var instances = Section("Instance preservation",
            Setting("Minimum repetitions", threshold, 182),
            Setting("Keep resident by name", _prefixes, 182),
            Setting("Preserve render queues", queues, 182));

        var tiers = Columns(GridLength.Star, GridLength.Star, 12);
        tiers.Add(geometry, 0);
        tiers.Add(streaming, 1);
        var form = new VerticalStackLayout { Padding = new Thickness(20, 16), Spacing = 12 };
        form.Add(paths);
        form.Add(tiers);
        form.Add(instances);

        var prepare = Action("Prepare", "PrepareWorldChunks", primary: true);
        prepare.Clicked += async (_, _) =>
        {
            if (_operation is null)
            {
                _operation = RunAsync();
                try { await _operation; }
                finally { _operation = null; }
            }
        };
        _open.IsVisible = false;
        _open.Clicked += async (_, _) => await OpenPreparedWorldAsync();
        var buttons = new HorizontalStackLayout { Spacing = 10, Children = { _open, prepare } };
        var controls = Columns(GridLength.Star, GridLength.Auto, 16);
        controls.Padding = new Thickness(20, 12);
        controls.SetDynamicResource(BackgroundColorProperty, "ContentBackgroundColor");
        controls.Add(_result, 0);
        controls.Add(buttons, 1);
        _form.RowDefinitions = new(new(GridLength.Star), new(GridLength.Auto));
        _form.Add(new ScrollView { Content = form }, 0, 0);
        _form.Add(controls, 0, 1);

        var meter = Columns(GridLength.Star, GridLength.Auto);
        _progress.VerticalOptions = LayoutOptions.Center;
        _percent.VerticalOptions = LayoutOptions.Center;
        meter.Add(_progress, 0);
        meter.Add(_percent, 1);
        _cancel.HorizontalOptions = LayoutOptions.End;
        _cancel.Clicked += (_, _) =>
        {
            _cancel.IsEnabled = false;
            _stage.Text = "Cancelling…";
            _cancellation?.Cancel();
        };
        var card = Card(new VerticalStackLayout { Spacing = 16, Children = { Heading("Preparing chunks"), _stage, meter, _cancel } });
        card.WidthRequest = 400;
        card.VerticalOptions = LayoutOptions.Center;
        card.HorizontalOptions = LayoutOptions.Center;
        _progressLayer.BackgroundColor = Color.FromArgb("#990E1014");
        _progressLayer.Add(card);
        Content = new Grid { Children = { _form, _progressLayer } };
    }

    string NextOutput(string prefix)
    {
        string name = prefix;
        for (int index = 2; Path.Exists(Path.Combine(_content, name)); index++)
        {
            name = $"{prefix}-{index}";
        }
        return name;
    }

    Grid PathRow(string title, Entry entry, string id)
    {
        var browse = Action("Browse…", id);
        browse.Clicked += async (_, _) => await BrowseAsync(entry);
        var path = Columns(GridLength.Star, GridLength.Auto);
        path.Add(entry, 0);
        path.Add(browse, 1);
        return Setting(title, path, 182);
    }

    async Task BrowseAsync(Entry entry)
    {
        try
        {
            string path;
            if (entry == _world)
            {
                var file = await FilePicker.Default.PickAsync(new PickOptions { PickerTitle = "Choose a Sailor world" });
                if (file is null)
                {
                    return;
                }
                if (!file.FullPath.EndsWith(".world", StringComparison.OrdinalIgnoreCase))
                {
                    throw new InvalidOperationException("Select a .world file.");
                }
                path = file.FullPath;
            }
            else
            {
                var folder = await FolderPicker.Default.PickAsync(_content, CancellationToken.None);
                if (!folder.IsSuccessful)
                {
                    return;
                }
                path = folder.Folder.Path;
                if (entry == _output)
                {
                    path = Path.Combine(path, "WorldChunks");
                }
            }
            WorkspacePathPolicy.EnsureInsideRoot(_content, path, entry.AutomationId);
            string relative = Path.GetRelativePath(_content, path).Replace('\\', '/');
            entry.Text = entry == _output ? NextOutput(relative) : relative;
        }
        catch (Exception error)
        {
            _result.Text = error.Message;
        }
    }

    async Task OpenPreparedWorldAsync()
    {
        if (_preparedWorld is null)
        {
            return;
        }
        _form.IsEnabled = false;
        try
        {
            var assets = MauiProgram.GetService<AssetsService>();
            var worlds = MauiProgram.GetService<WorldService>();
            long epoch = worlds.WorkspaceEpoch;
            string path = WorkspacePathPolicy.ResolveOwnedPath(_content, _preparedWorld, "Streamed world");
            var world = await assets.ResolveWorldAsync(path);
            if (world is null)
            {
                await MauiProgram.GetService<EngineService>().RequestAssetReloadAsync();
                await assets.RefreshAsync();
                world = await assets.ResolveWorldAsync(path);
            }
            if (world is null || epoch != worlds.WorkspaceEpoch || Window is null)
            {
                throw new InvalidOperationException("The streamed world is unavailable in the active project.");
            }
            await worlds.OpenWorldWithSavePromptAsync(this, world);
        }
        catch (Exception error)
        {
            _result.Text = error.Message;
        }
        finally
        {
            _form.IsEnabled = true;
        }
    }

    public async Task CancelAsync()
    {
        _cancellation?.Cancel();
        if (_operation is { } operation)
        {
            await operation;
        }
    }

    async Task RunAsync()
    {
        WorldChunkOptions options;
        try
        {
            options = new()
            {
                World = _world.Text ?? "", Output = _output.Text ?? "", ReuseFrom = _reuse.Text,
                CellSize = Float(_cell), Ratio = Float(_ratio) / 100, Error = Float(_error) / 100,
                FarRatio = Float(_farRatio) / 100, FarError = Float(_farError) / 100,
                UseGridStreaming = _gridStreaming.IsChecked, Hysteresis = Float(_hysteresis),
                MaxConcurrentLoads = Integer(_concurrent), MaxPublicationsPerFrame = Integer(_publications),
                PathTracing = _rayTracing.IsChecked, PreserveInstancingMinCount = Integer(_instances),
                ResidentNamePrefixes = (_prefixes.Text ?? "").Split(',', StringSplitOptions.TrimEntries | StringSplitOptions.RemoveEmptyEntries),
                PreserveRenderQueues = _queues.Where(pair => pair.Value.IsChecked).Select(pair => pair.Key).ToArray(),
            };
            if (!options.UseGridStreaming)
            {
                options = options with
                {
                    FullDistance = Float(_fullDistance), ProxySwitchDistance = Float(_switchDistance),
                    ProxyDistance = Float(_proxyDistance),
                };
            }
        }
        catch (FormatException error)
        {
            _result.Text = error.Message;
            return;
        }

        using var cancellation = new CancellationTokenSource();
        _cancellation = cancellation;
        _form.IsEnabled = false;
        _open.IsVisible = false;
        _progressLayer.IsVisible = true;
        _cancel.IsEnabled = true;
        _stage.Text = "Starting preparation";
        _progress.Progress = 0;
        _percent.Text = "0%";
        _result.Text = "";
        var progress = new Progress<WorldChunkProgress>(update =>
        {
            if (_cancellation != cancellation || cancellation.IsCancellationRequested)
            {
                return;
            }
            _stage.Text = update.Detail is null ? update.Stage : $"{update.Stage} · {update.Detail}";
            _progress.Progress = update.Fraction;
            _percent.Text = update.Fraction.ToString("P0", CultureInfo.InvariantCulture);
        });
        try
        {
            var result = await _preparation.PrepareAsync(_content, _engineContent, options, progress, cancellation.Token);
            _preparedWorld = result.StreamedWorld;
            _open.IsVisible = true;
            _result.Text = $"{result.Chunks} chunks · {result.StreamedPrefabs} streamed objects · {result.ResidentPrefabs} resident objects\n{result.StreamedWorld}";
        }
        catch (OperationCanceledException)
        {
            _result.Text = "Preparation cancelled";
        }
        catch (Exception error)
        {
            _result.Text = error.Message;
        }
        finally
        {
            _cancellation = null;
            _progressLayer.IsVisible = false;
            _form.IsEnabled = true;
        }
    }

    static Grid Columns(GridLength left, GridLength right, double spacing = 8) =>
        new() { ColumnDefinitions = new(new(left), new(right)), ColumnSpacing = spacing };

    static Border Section(string title, params View[] rows)
    {
        var content = new VerticalStackLayout { Spacing = 6 };
        var heading = Heading(title);
        heading.Margin = new Thickness(0, 0, 0, 4);
        content.Add(heading);
        foreach (var row in rows)
        {
            content.Add(row);
        }
        return Card(content);
    }

    static Border Card(View content)
    {
        var border = new Border
        {
            Padding = 14,
            StrokeThickness = 1,
            StrokeShape = new RoundRectangle { CornerRadius = 8 },
            Content = content,
        };
        border.SetDynamicResource(Border.BackgroundColorProperty, "ContentBackgroundColor");
        return border;
    }

    static Label Heading(string title) => new() { Text = title, FontAttributes = FontAttributes.Bold, FontSize = 16 };

    static Grid Setting(string title, View field, double labelWidth = 0)
    {
        var row = labelWidth > 0 ? Columns(new GridLength(labelWidth), GridLength.Star) : Columns(GridLength.Star, new GridLength(88));
        row.MinimumHeightRequest = 33;
        row.Add(new Label { Text = title, FontSize = 14, VerticalOptions = LayoutOptions.Center }, 0);
        row.Add(field, 1);
        return row;
    }

    static Entry Input(string title, string text, string? hint = null, Keyboard? keyboard = null)
    {
        var entry = new Entry
        {
            Text = text, Placeholder = hint, Keyboard = keyboard ?? Keyboard.Default, AutomationId = title,
            FontSize = 14, HeightRequest = 32, VerticalOptions = LayoutOptions.Center,
            PlaceholderColor = Color.FromArgb("#989BA5"),
        };
        SemanticProperties.SetDescription(entry, title);
        return entry;
    }

    static Entry Number(string title, float value)
    {
        var entry = Input(title, value.ToString("G7", CultureInfo.InvariantCulture), keyboard: Keyboard.Numeric);
        entry.HorizontalTextAlignment = TextAlignment.End;
        return entry;
    }

    static CheckBox Checkbox(string title) => new() { AutomationId = title, HeightRequest = 29, WidthRequest = 29 };
    static View Toggle(string title, CheckBox check)
    {
        var label = new Label { Text = title, FontSize = 14, VerticalOptions = LayoutOptions.Center };
        var tap = new TapGestureRecognizer();
        tap.Tapped += (_, _) => check.IsChecked = !check.IsChecked;
        label.GestureRecognizers.Add(tap);
        return new HorizontalStackLayout { Spacing = 2, Children = { check, label } };
    }

    static Button Action(string text, string id, bool primary = false)
    {
        var button = new Button { Text = text, AutomationId = id, CornerRadius = 6, FontSize = 13, Padding = new Thickness(14, 4) };
        if (primary)
        {
            button.SetDynamicResource(Button.BackgroundColorProperty, "PrimaryColor");
            button.TextColor = Colors.White;
        }
        return button;
    }

    static float Float(Entry input) => float.TryParse(input.Text, NumberStyles.Float, CultureInfo.InvariantCulture, out float value) ||
        float.TryParse(input.Text, NumberStyles.Float, CultureInfo.CurrentCulture, out value) ? value :
        throw new FormatException($"Enter a number for {input.AutomationId}.");

    static int Integer(Entry input) => int.TryParse(input.Text, CultureInfo.InvariantCulture, out int value) ? value :
        throw new FormatException($"Enter a whole number for {input.AutomationId}.");
}
