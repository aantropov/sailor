#nullable enable

using System.Collections.ObjectModel;
using System.Collections.Specialized;
using System.Text.RegularExpressions;

namespace SailorEditor.Workflow;

public sealed class TreeFilter
{
    readonly Regex? pattern;
    readonly HashSet<string> collapsed = new(StringComparer.Ordinal);

    public string? Error { get; private set; }
    public bool Active { get; }

    public TreeFilter(string? query)
    {
        if (string.IsNullOrWhiteSpace(query))
        {
            return;
        }

        Active = true;
        try
        {
            pattern = new Regex(query, RegexOptions.IgnoreCase | RegexOptions.CultureInvariant,
                TimeSpan.FromMilliseconds(25));
        }
        catch (ArgumentException)
        {
            Error = "Invalid regular expression";
        }
    }

    public bool Matches(string? name)
    {
        if (!Active)
        {
            return true;
        }
        if (Error is not null)
        {
            return false;
        }

        try
        {
            return pattern!.IsMatch(name ?? string.Empty);
        }
        catch (RegexMatchTimeoutException)
        {
            Error = "Search timed out. Simplify the expression.";
            return false;
        }
    }

    // Expansion during a search is local to the query. Preserve the original tree.
    public bool Expanded(string id) => !collapsed.Contains(id);

    public void Toggle(string id)
    {
        if (!collapsed.Remove(id))
        {
            collapsed.Add(id);
        }
    }

    public IReadOnlyList<HierarchyProjectionNode> Hierarchy(IReadOnlyList<HierarchyProjectionNode> roots)
    {
        if (!Active || roots.Count == 0)
        {
            return roots;
        }

        var result = new List<HierarchyProjectionNode>();
        foreach (var node in roots)
        {
            var children = Hierarchy(node.Children);
            if (children.Count > 0 || Matches(node.Label))
            {
                result.Add(node with { Children = children, IsExpanded = children.Count > 0 && Expanded(node.Id) });
            }
            if (Error is not null)
            {
                return [];
            }
        }
        return result;
    }

    public static HashSet<int> FolderPaths(IReadOnlyDictionary<int, int> parents, IEnumerable<int> matches)
    {
        var result = new HashSet<int>();
        foreach (var match in matches)
        {
            var id = match;
            while (parents.TryGetValue(id, out var parent) && result.Add(id))
            {
                id = parent;
            }
        }
        return result;
    }
}

// Large search changes should cause one layout pass. Small edits retain row identity and scroll position.
internal sealed class TreeRows<T> : ObservableCollection<T>
{
    public bool TryReplaceLargeChange(IReadOnlyList<T> rows)
    {
        const int batchThreshold = 64;
        var changes = Math.Abs(Count - rows.Count);
        for (var i = 0; changes < batchThreshold && i < Math.Min(Count, rows.Count); ++i)
        {
            if (!EqualityComparer<T>.Default.Equals(this[i], rows[i]))
            {
                ++changes;
            }
        }
        if (changes < batchThreshold)
        {
            return false;
        }

        CheckReentrancy();
        Items.Clear();
        foreach (var row in rows)
        {
            Items.Add(row);
        }
        OnPropertyChanged(new(nameof(Count)));
        OnPropertyChanged(new("Item[]"));
        OnCollectionChanged(new(NotifyCollectionChangedAction.Reset));
        return true;
    }
}
