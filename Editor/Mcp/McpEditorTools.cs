#nullable enable

using ModelContextProtocol;
using ModelContextProtocol.Server;
using SailorEditor.AI;
using SailorEditor.Commands;
using SailorEditor.Scene;
using SailorEditor.Services;
using SailorEditor.Workspace;

namespace SailorEditor.Mcp;

public sealed record McpEditorStateSnapshot(
    string ProjectMode,
    string ProjectName,
    string ProjectRoot,
    string? WorldId,
    string EngineState,
    bool IsPlayMode,
    IReadOnlyList<string> SelectionIds,
    long WorkspaceEpoch,
    int UndoCount,
    int RedoCount);

public sealed record McpEditorRenderModeSnapshot(
    bool Succeeded,
    string Mode,
    string Message);

internal sealed class McpEditorTools
{
    readonly IEditorThreadDispatcher _editorThread;
    readonly IAIEditorContextProvider _contextProvider;
    readonly WorkspaceUiService _workspaceUi;
    readonly EngineService _engine;
    readonly ICommandHistoryService _history;
    readonly AIOperatorService _aiOperator;
    readonly McpSceneSnapshotBuilder _sceneSnapshots;
    readonly McpSceneBatchExecutor _sceneBatch;
    readonly McpLandscapeOperations _landscapeOperations;
    readonly McpAssetOperations _assetOperations;
    readonly McpWorkspaceOperations _workspaceOperations;
    readonly McpCSharpEvaluator _csharpEvaluator;
    readonly WorldChunkPreparationService _worldChunks;

    public McpEditorTools(
        IEditorThreadDispatcher editorThread,
        IAIEditorContextProvider contextProvider,
        WorkspaceUiService workspaceUi,
        EngineService engine,
        ICommandHistoryService history,
        AIOperatorService aiOperator,
        McpSceneSnapshotBuilder sceneSnapshots,
        McpSceneBatchExecutor sceneBatch,
        McpLandscapeOperations landscapeOperations,
        McpAssetOperations assetOperations,
        McpWorkspaceOperations workspaceOperations,
        McpCSharpEvaluator csharpEvaluator,
        WorldChunkPreparationService worldChunks)
    {
        _editorThread = editorThread;
        _contextProvider = contextProvider;
        _workspaceUi = workspaceUi;
        _engine = engine;
        _history = history;
        _aiOperator = aiOperator;
        _sceneSnapshots = sceneSnapshots;
        _sceneBatch = sceneBatch;
        _landscapeOperations = landscapeOperations;
        _assetOperations = assetOperations;
        _workspaceOperations = workspaceOperations;
        _csharpEvaluator = csharpEvaluator;
        _worldChunks = worldChunks;
    }

    public McpServerTool[] CreateTools() =>
    [
        McpServerTool.Create(
            (CancellationToken cancellationToken) =>
                GetEditorStateAsync(cancellationToken),
            new()
            {
                Name = "sailor_editor_get_state",
                Description =
                    "Get the active Sailor Editor project, engine, world, selection and undo state.",
                UseStructuredContent = true,
            }),
        McpServerTool.Create(
            (ulong viewportId, CancellationToken cancellationToken) =>
                _engine.CaptureRemoteViewportFrameEvidenceAsync(viewportId, cancellationToken),
            new()
            {
                Name = "sailor_editor_capture_viewport_evidence",
                Description =
                    "Explicitly sample the last presented macOS viewport frame (primary viewport ID: 1). " +
                    "Returns captured frame/generation, pixel samples and checksum; does not save an image. " +
                    "Fails if no frame is ready or the viewport is busy. Ordinary status queries never capture pixels.",
            }),
        McpServerTool.Create(
            (CancellationToken cancellationToken) =>
                GetRenderModeAsync(cancellationToken),
            new()
            {
                Name = "sailor_editor_get_render_mode",
                Description =
                    "Get the active Scene View rendering mode. Canonical modes are lit, ambient_occlusion, cascades and light_tiles.",
                UseStructuredContent = true,
            }),
        McpServerTool.Create(
            (string mode, CancellationToken cancellationToken) =>
                SetRenderModeAsync(mode, cancellationToken),
            new()
            {
                Name = "sailor_editor_set_render_mode",
                Description =
                    "Set the transient Scene View rendering mode without changing the scene or project settings. " +
                    "Accepted canonical modes are lit, ambient_occlusion, cascades and light_tiles.",
                UseStructuredContent = true,
            }),
        McpServerTool.Create(
            (bool includeYaml, CancellationToken cancellationToken) =>
                GetSceneHierarchyAsync(includeYaml, cancellationToken),
            new()
            {
                Name = "sailor_scene_get_hierarchy",
                Description =
                    "Get the current scene hierarchy with GameObject/component instance IDs. " +
                    "Set includeYaml=true only when the full native scene document is needed.",
                UseStructuredContent = true,
            }),
        McpServerTool.Create(
            (string instanceId, CancellationToken cancellationToken) =>
                GetSceneObjectAsync(instanceId, cancellationToken),
            new()
            {
                Name = "sailor_scene_get_object",
                Description = "Get one current GameObject and its components by instance ID.",
                UseStructuredContent = true,
            }),
        McpServerTool.Create(
            (CancellationToken cancellationToken) =>
                GetComponentTypesAsync(cancellationToken),
            new()
            {
                Name = "sailor_types_list_components",
                Description =
                    "List canonical reflected component types, editable properties, defaults, enums and object-reference target types.",
                UseStructuredContent = true,
            }),
        McpServerTool.Create(
            (bool confirm,
                long? expectedWorkspaceEpoch,
                string? description,
                McpSceneOperation[] operations,
                CancellationToken cancellationToken) =>
                ApplySceneBatchAsync(
                    confirm,
                    expectedWorkspaceEpoch,
                    description,
                    operations,
                    cancellationToken),
            new()
            {
                Name = "sailor_scene_apply_batch",
                Description =
                    "Atomically mutate the current scene through normal Editor commands. " +
                    "Supported kinds: create_game_object, update_game_object, destroy_game_object, " +
                    "reparent_game_object, add_component, update_component, remove_component, " +
                    "reset_component, select, focus. References beginning with '$' resolve an earlier operation alias. " +
                    "Pass the workspace epoch returned by sailor_editor_get_state to reject stale plans. " +
                    "Mutations require confirm=true and successful batches are one undo entry.",
                UseStructuredContent = true,
            }),
        McpServerTool.Create(
            (string targetComponentId,
                long offset,
                int limit,
                CancellationToken cancellationToken) =>
                GetLandscapeVegetationAsync(
                    targetComponentId,
                    offset,
                    limit,
                    cancellationToken),
            new()
            {
                Name = "sailor_landscape_get_vegetation",
                Description =
                    "Read the binary vegetation asset referenced by a LandscapeComponent and return its exact fileId, " +
                    "versioned binary format and a paged list of per-instance matrices/settings. " +
                    "Matrices are Landscape-local and column-major. offset is a global instance index; limit is clamped to 1..4096.",
                UseStructuredContent = true,
            }),
        McpServerTool.Create(
            (McpLandscapeApplyRequest request, CancellationToken cancellationToken) =>
                ApplyLandscapeAsync(request, cancellationToken),
            new()
            {
                Name = "sailor_landscape_apply",
                Description =
                    "Create or fully author a LandscapeComponent from a level description. " +
                    "Resolve material, texture and model fileIds with sailor_assets_list/get first. " +
                    "The request replaces terrain stamps and all vegetation profiles atomically. " +
                    "Set vegetationFileId to link an existing Landscape.vegetation binary asset. " +
                    "A vegetation materialFileId is optional; leave it empty to use the GLB materials. " +
                    "Vegetation shadows accept None, NearOnly, or All. Leave targetComponentId empty to create a new Landscape GameObject. " +
                    "Pass the current workspace epoch and confirm=true; the complete edit is one undo entry.",
                UseStructuredContent = true,
            }),
        McpServerTool.Create(
            (bool confirm,
                long? expectedWorkspaceEpoch,
                string targetComponentId,
                CancellationToken cancellationToken) =>
                RegenerateLandscapeAsync(
                    confirm,
                    expectedWorkspaceEpoch,
                    targetComponentId,
                    cancellationToken),
            new()
            {
                Name = "sailor_landscape_regenerate",
                Description =
                    "Reload its linked Landscape.vegetation asset, then regenerate terrain, vegetation, render proxies and collision. " +
                    "Requires its component instance ID, the current workspace epoch and confirm=true.",
                UseStructuredContent = true,
            }),
        McpServerTool.Create(
            (WorldChunkOptions options, IProgress<ProgressNotificationValue> progress, CancellationToken cancellationToken) =>
                PrepareWorldChunksAsync(options, progress, cancellationToken),
            new()
            {
                Name = "sailor_world_chunks_prepare",
                Description =
                    "Prepare a saved .world asset into a streamed world, manifest and near/far HLOD proxies. " +
                    "World, output and optional reuseFrom paths are relative to the active project's Content. " +
                    "Output must be a new directory. Settings include distances, HLOD ratios/errors, streaming budgets, " +
                    "path tracing, resident name prefixes and instance preservation. Supports cancellation and MCP progress.",
                UseStructuredContent = true,
            }),
        McpServerTool.Create(
            (bool confirm,
                string code,
                int timeoutMs,
                CancellationToken cancellationToken) =>
                EvalCSharpAsync(confirm, code, timeoutMs, cancellationToken),
            new()
            {
                Name = "sailor_editor_eval_csharp",
                Description =
                    "Compile trusted C# code out of process, then evaluate it inside Sailor Editor with Services, EditorThread, " +
                    "CancellationToken and Print available. The code is the body of an async method; use return to provide a result. " +
                    "This is an unrestricted local operation and requires confirm=true. timeoutMs is clamped to 100..30000.",
                UseStructuredContent = true,
            }),
        McpServerTool.Create(
            (bool confirm, CancellationToken cancellationToken) =>
                SaveSceneAsync(confirm, cancellationToken),
            new()
            {
                Name = "sailor_scene_save",
                Description =
                    "Save the current scene through the normal Editor save command. " +
                    "An untitled scene opens the standard save dialog. Requires confirm=true.",
                UseStructuredContent = true,
            }),
        McpServerTool.Create(
            (bool confirm,
                string configuration,
                bool configure,
                CancellationToken cancellationToken) =>
                BuildWorkspaceAsync(
                    confirm,
                    configuration,
                    configure,
                    cancellationToken),
            new()
            {
                Name = "sailor_workspace_build",
                Description =
                    "Configure and build the active workspace generated CMake project. " +
                    "Configuration may be Debug, Release, RelWithDebInfo or MinSizeRel. Requires confirm=true.",
                UseStructuredContent = true,
            }),
        McpServerTool.Create(
            (bool confirm, CancellationToken cancellationToken) =>
                UndoAsync(confirm, cancellationToken),
            new()
            {
                Name = "sailor_scene_undo",
                Description = "Undo the latest Editor history entry. Requires confirm=true.",
                UseStructuredContent = true,
            }),
        McpServerTool.Create(
            (bool confirm, CancellationToken cancellationToken) =>
                RedoAsync(confirm, cancellationToken),
            new()
            {
                Name = "sailor_scene_redo",
                Description = "Redo the latest Editor history entry. Requires confirm=true.",
                UseStructuredContent = true,
            }),
        McpServerTool.Create(
            (string? path,
                string? type,
                bool recursive,
                CancellationToken cancellationToken) =>
                ListAssetsAsync(path, type, recursive, cancellationToken),
            new()
            {
                Name = "sailor_assets_list",
                Description =
                    "List assets known to the Editor cache under a path. " +
                    "Relative paths are searched in every mounted Content root; an empty path searches all roots.",
                UseStructuredContent = true,
            }),
        McpServerTool.Create(
            (string target, CancellationToken cancellationToken) =>
                GetAssetAsync(target, cancellationToken),
            new()
            {
                Name = "sailor_assets_get",
                Description =
                    "Resolve an asset by fileId or source path, lazily load its typed asset info and return its properties.",
                UseStructuredContent = true,
            }),
        McpServerTool.Create(
            (bool confirm,
                string kind,
                string? target,
                string? destinationFolder,
                string? newName,
                string? folderPath,
                string? folderName,
                CancellationToken cancellationToken) =>
                ApplyAssetOperationAsync(
                    confirm,
                    kind,
                    target,
                    destinationFolder,
                    newName,
                    folderPath,
                    folderName,
                    cancellationToken),
            new()
            {
                Name = "sailor_assets_apply",
                Description =
                    "Run one normal Editor asset command. Supported kinds: rename_asset, delete_asset, " +
                    "duplicate_asset, move_asset, reimport_asset, create_folder, rename_folder, " +
                    "delete_folder, move_folder. Mutations require confirm=true.",
                UseStructuredContent = true,
            }),
    ];

    async Task<WorldChunkResult> PrepareWorldChunksAsync(WorldChunkOptions options,
        IProgress<ProgressNotificationValue> progress, CancellationToken cancellationToken)
    {
        var context = await _editorThread.InvokeAsync(
            () => Task.FromResult((_engine.GetLaunchContext(), _engine.EngineContentDirectory)), cancellationToken);
        return await _worldChunks.PrepareAsync(context.Item1.ContentDirectory, context.Item2, options,
            new WorldChunkMcpProgress(progress), cancellationToken).ConfigureAwait(false);
    }

    sealed class WorldChunkMcpProgress(IProgress<ProgressNotificationValue> progress) : IProgress<WorldChunkProgress>
    {
        public void Report(WorldChunkProgress update) => progress.Report(new()
        {
            Progress = (float)(update.Fraction * 100),
            Total = 100,
            Message = update.Detail is null ? update.Stage : $"{update.Stage} · {update.Detail}",
        });
    }

    public Task<McpEditorStateSnapshot> GetEditorStateAsync(
        CancellationToken cancellationToken = default) =>
        _editorThread.InvokeAsync(
            () =>
            {
                var projection = _workspaceUi.Projection;
                var context = _contextProvider.GetCurrentContext();
                return Task.FromResult(new McpEditorStateSnapshot(
                    projection.Mode.ToString(),
                    projection.ActiveProjectName,
                    projection.ActiveRootPath,
                    context.ActiveWorldId,
                    _engine.State.ToString(),
                    context.IsPlayMode,
                    context.SelectionIds,
                    _history.WorkspaceEpoch,
                    _history.UndoCount,
                    _history.RedoCount));
            },
            cancellationToken);

    public Task<McpSceneHierarchySnapshot> GetSceneHierarchyAsync(
        bool includeYaml,
        CancellationToken cancellationToken = default) =>
        _editorThread.InvokeAsync(
            () => Task.FromResult(_sceneSnapshots.Build(includeYaml)),
            cancellationToken);

    public Task<McpEditorRenderModeSnapshot> GetRenderModeAsync(
        CancellationToken cancellationToken = default) =>
        _editorThread.InvokeAsync(
            async () =>
            {
                var mode = await _engine.GetEditorRenderModeAsync(
                    cancellationToken);
                return mode is not null
                    ? new McpEditorRenderModeSnapshot(
                        true,
                        SceneViewRenderModeNames.ToExternalName(mode.Value),
                        "Scene View render mode read successfully.")
                    : new McpEditorRenderModeSnapshot(
                        false,
                        string.Empty,
                        "The Engine is not running or rejected the render mode query.");
            },
            cancellationToken);

    public Task<McpEditorRenderModeSnapshot> SetRenderModeAsync(
        string mode,
        CancellationToken cancellationToken = default) =>
        _editorThread.InvokeAsync(
            async () =>
            {
                if (!SceneViewRenderModeNames.TryParse(mode, out var parsed))
                {
                    return new McpEditorRenderModeSnapshot(
                        false,
                        string.Empty,
                        "Unsupported render mode. Use one of: " +
                        string.Join(", ", SceneViewRenderModeNames.Supported) + ".");
                }

                var succeeded = await _engine.SetEditorRenderModeAsync(
                    parsed,
                    cancellationToken);
                return new McpEditorRenderModeSnapshot(
                    succeeded,
                    succeeded
                        ? SceneViewRenderModeNames.ToExternalName(parsed)
                        : string.Empty,
                    succeeded
                        ? "Scene View render mode updated."
                        : "The Engine is not running or rejected the render mode command.");
            },
            cancellationToken);

    public Task<McpGameObjectSnapshot?> GetSceneObjectAsync(
        string instanceId,
        CancellationToken cancellationToken = default) =>
        _editorThread.InvokeAsync(
            () => Task.FromResult(_sceneSnapshots.BuildObject(instanceId)),
            cancellationToken);

    public Task<IReadOnlyList<McpComponentTypeSchema>> GetComponentTypesAsync(
        CancellationToken cancellationToken = default) =>
        _editorThread.InvokeAsync(
            () => Task.FromResult(_sceneSnapshots.BuildComponentSchemas()),
            cancellationToken);

    public Task<McpSceneBatchResult> ApplySceneBatchAsync(
        bool confirm,
        long? expectedWorkspaceEpoch,
        string? description,
        IReadOnlyList<McpSceneOperation> operations,
        CancellationToken cancellationToken = default) =>
        _editorThread.InvokeAsync(
            () => _sceneBatch.ExecuteAsync(
                new McpSceneBatchRequest(
                    confirm,
                    expectedWorkspaceEpoch,
                    description,
                    operations ?? Array.Empty<McpSceneOperation>()),
                cancellationToken),
            cancellationToken);

    public Task<McpSceneBatchResult> ApplyLandscapeAsync(
        McpLandscapeApplyRequest request,
        CancellationToken cancellationToken = default) =>
        _editorThread.InvokeAsync(
            () => _landscapeOperations.ApplyAsync(request, cancellationToken),
            cancellationToken);

    public Task<McpSceneBatchResult> RegenerateLandscapeAsync(
        bool confirm,
        long? expectedWorkspaceEpoch,
        string targetComponentId,
        CancellationToken cancellationToken = default) =>
        _editorThread.InvokeAsync(
            () => _landscapeOperations.RegenerateAsync(
                confirm,
                expectedWorkspaceEpoch,
                targetComponentId,
                cancellationToken),
            cancellationToken);

    public Task<McpLandscapeVegetationSnapshot> GetLandscapeVegetationAsync(
        string targetComponentId,
        long offset,
        int limit,
        CancellationToken cancellationToken = default) =>
        _editorThread.InvokeAsync(
            () => Task.FromResult(_landscapeOperations.GetVegetation(
                targetComponentId,
                offset,
                limit)),
            cancellationToken);

    public Task<object> UndoAsync(
        bool confirm,
        CancellationToken cancellationToken = default) =>
        _editorThread.InvokeAsync<object>(
            async () =>
            {
                if (!confirm)
                    return new { succeeded = false, message = "Undo requires confirm=true.", undoCount = _history.UndoCount, redoCount = _history.RedoCount };
                var succeeded = await _history.UndoAsync(
                    new CommandOrigin(CommandOriginKind.AI, "MCP", "External MCP Agent"),
                    cancellationToken);
                RecordHistoryExecution("MCP undo", succeeded);
                return new { succeeded, message = succeeded ? "Undo completed." : "Nothing was undone.", undoCount = _history.UndoCount, redoCount = _history.RedoCount };
            },
            cancellationToken);

    public async Task<McpCSharpEvalResult> EvalCSharpAsync(
        bool confirm,
        string code,
        int timeoutMs,
        CancellationToken cancellationToken = default)
    {
        if (!confirm)
            return new McpCSharpEvalResult(false, null, null, string.Empty, "C# evaluation requires confirm=true.");

        var result = await Task.Run(
            () => _csharpEvaluator.EvaluateAsync(code, timeoutMs, cancellationToken),
            cancellationToken);
        await _editorThread.InvokeAsync(
            () =>
            {
                _aiOperator.RecordExternalExecution(
                    "MCP C# eval",
                    AIActionSafety.ConfirmRequired,
                    result.Succeeded ? AIProposalState.Executed : AIProposalState.Failed,
                    [new AIActionExecutionItem("Evaluate C#", result.Succeeded, result.Error)],
                    result.Succeeded ? "C# evaluation completed." : "C# evaluation failed.");
                return Task.CompletedTask;
            },
            cancellationToken);
        return result;
    }

    public Task<object> RedoAsync(
        bool confirm,
        CancellationToken cancellationToken = default) =>
        _editorThread.InvokeAsync<object>(
            async () =>
            {
                if (!confirm)
                    return new { succeeded = false, message = "Redo requires confirm=true.", undoCount = _history.UndoCount, redoCount = _history.RedoCount };
                var succeeded = await _history.RedoAsync(
                    new CommandOrigin(CommandOriginKind.AI, "MCP", "External MCP Agent"),
                    cancellationToken);
                RecordHistoryExecution("MCP redo", succeeded);
                return new { succeeded, message = succeeded ? "Redo completed." : "Nothing was redone.", undoCount = _history.UndoCount, redoCount = _history.RedoCount };
            },
            cancellationToken);

    void RecordHistoryExecution(string title, bool succeeded) =>
        _aiOperator.RecordExternalExecution(
            title,
            AIActionSafety.ConfirmRequired,
            succeeded ? AIProposalState.Executed : AIProposalState.Failed,
            [new AIActionExecutionItem(title, succeeded, null)],
            succeeded ? title + " completed." : title + " did not change history.");

    public Task<IReadOnlyList<McpAssetSnapshot>> ListAssetsAsync(
        string? path,
        string? type,
        bool recursive,
        CancellationToken cancellationToken = default) =>
        _editorThread.InvokeAsync(
            () => _assetOperations.ListAsync(
                path,
                type,
                recursive,
                cancellationToken),
            cancellationToken);

    public Task<McpAssetSnapshot?> GetAssetAsync(
        string target,
        CancellationToken cancellationToken = default) =>
        _editorThread.InvokeAsync(
            () => _assetOperations.GetAsync(target, cancellationToken),
            cancellationToken);

    public Task<McpAssetMutationResult> ApplyAssetOperationAsync(
        bool confirm,
        string kind,
        string? target,
        string? destinationFolder,
        string? newName,
        string? folderPath,
        string? folderName,
        CancellationToken cancellationToken = default) =>
        _editorThread.InvokeAsync(
            () => _assetOperations.ExecuteAsync(
                confirm,
                kind,
                target,
                destinationFolder,
                newName,
                folderPath,
                folderName,
                cancellationToken),
            cancellationToken);

    public Task<object> SaveSceneAsync(
        bool confirm,
        CancellationToken cancellationToken = default) =>
        _editorThread.InvokeAsync<object>(
            async () =>
            {
                var result = await _workspaceOperations.SaveSceneAsync(
                    confirm,
                    cancellationToken);
                return new
                {
                    result.Succeeded,
                    result.Message,
                    result.Value,
                };
            },
            cancellationToken);

    public Task<object> BuildWorkspaceAsync(
        bool confirm,
        string configuration,
        bool configure,
        CancellationToken cancellationToken = default) =>
        _editorThread.InvokeAsync<object>(
            async () =>
            {
                var result = await _workspaceOperations.BuildWorkspaceAsync(
                    confirm,
                    configuration,
                    configure,
                    cancellationToken);
                if (result.Value is WorkspaceBuildResult buildResult)
                    return buildResult;

                return new
                {
                    result.Succeeded,
                    result.Message,
                };
            },
            cancellationToken);
}
