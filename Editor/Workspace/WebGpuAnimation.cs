#nullable enable

using System.Globalization;
using System.Numerics;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using Map = YamlDotNet.RepresentationModel.YamlMappingNode;
using Gltf = SailorEditor.Workspace.WorldChunkGeometry.Gltf;

namespace SailorEditor.Workspace;

internal sealed partial class WebGpuAssets
{
    static string Number<T>(T value) where T : IFormattable => value.ToString(null, CultureInfo.InvariantCulture);

    void AddModelAsset(Guid id, Asset model, Gltf gltf)
    {
        if (_package.Children.ContainsKey(id.ToString()))
        {
            return;
        }
        string path = Path.GetRelativePath(content, model.Path);
        if (path.StartsWith(".." + Path.DirectorySeparatorChar, StringComparison.Ordinal))
        {
            path = Path.GetRelativePath(engineContent, model.Path);
        }
        var entry = new Map { { "type", "model" }, { "variants", new YamlDotNet.RepresentationModel.YamlSequenceNode() }, { "metadata", model.Metadata }, { "path", path.Replace('\\', '/') } };
        _package.Add(id.ToString(), entry);
        if (!gltf.Root.TryGetProperty("skins", out var skins) || skins.GetArrayLength() == 0)
        {
            return;
        }
        var skin = skins[0];
        int count = skin.GetProperty("joints").GetArrayLength();
        if (count is < 1 or > ushort.MaxValue)
        {
            throw new InvalidDataException("Invalid glTF skin size.");
        }
        entry.Add("bones", Number(count));
        entry.Add("offset", Number(assets.Position));
        var matrices = new Matrix4x4[count];
        if (skin.TryGetProperty("inverseBindMatrices", out var index))
        {
            var bind = gltf.GetAccessor(index.GetInt32(), 16);
            if (bind.Type != 5126 || bind.Count != count)
            {
                throw new InvalidDataException("Invalid inverse bind matrices.");
            }
            var floats = MemoryMarshal.Cast<Matrix4x4, float>(matrices.AsSpan());
            for (int i = 0; i < floats.Length; ++i)
            {
                float value = bind.Value(i / 16, i % 16);
                floats[i] = float.IsFinite(value) ? value : throw new InvalidDataException("Nonfinite inverse bind matrix.");
            }
        }
        else
        {
            Array.Fill(matrices, Matrix4x4.Identity);
        }
        assets.Write(MemoryMarshal.AsBytes(matrices.AsSpan()));
        foreach (var node in Items(model.Metadata, "animations"))
        {
            if (AssetId(node, "animations") is { } clip)
            {
                AddClip(clip, model.Path, gltf);
            }
        }
    }

    void AddAnimator(Map properties)
    {
        if (Reference(properties, "animation") is { } clip)
        {
            AddClip(clip);
        }
        if (Reference(properties, "controller") is { } controller && !_package.Children.ContainsKey(controller.ToString()))
        {
            var graph = Read(Resolve(controller, "AnimationController").Path);
            _package.Add(controller.ToString(), new Map { { "type", "controller" }, { "data", graph } });
        }
        if (Reference(properties, "animationSet") is { } set && !_package.Children.ContainsKey(set.ToString()))
        {
            var data = Read(Resolve(set, "AnimationSet").Path);
            _package.Add(set.ToString(), new Map { { "type", "set" }, { "data", data } });
            foreach (Map item in Items(data, "clips"))
            {
                if (Reference(item, "animation") is { } slot)
                {
                    AddClip(slot);
                }
            }
        }
    }

    void AddClip(Guid id, string? path = null, Gltf? source = null)
    {
        if (_package.Children.ContainsKey(id.ToString()))
        {
            return;
        }
        var asset = Resolve(id, "Animation");
        List<ReadOnlyMemory<byte>>? buffers = null;
        using var document = path == asset.Path ? null : WorldChunkGeometry.OpenGltf(asset.Path, out buffers);
        var gltf = document == null ? source! : new Gltf(asset.Path, document.RootElement, buffers!);
        var skin = gltf.Root.GetProperty("skins")[Integer(asset.Metadata, "skinIndex", 0)];
        var clip = gltf.Root.GetProperty("animations")[Integer(asset.Metadata, "animationIndex", 0)];
        var nodes = gltf.Root.GetProperty("nodes").EnumerateArray().ToArray();
        var joints = skin.GetProperty("joints").EnumerateArray().Select(node => node.GetInt32()).ToArray();
        var parents = Enumerable.Repeat(-1, nodes.Length).ToArray();
        var bone = Enumerable.Repeat(-1, nodes.Length).ToArray();
        for (int i = 0; i < joints.Length; i++)
        {
            bone[joints[i]] = i;
        }
        for (int i = 0; i < nodes.Length; ++i)
        {
            if (!nodes[i].TryGetProperty("children", out var children))
            {
                continue;
            }
            foreach (var child in children.EnumerateArray())
            {
                parents[child.GetInt32()] = i;
            }
        }
        // Collapse helper nodes into the nearest joint, as in AnimationImporter.
        var hierarchy = new int[joints.Length];
        ulong signature = 14695981039346656037;
        void Hash(ReadOnlySpan<byte> bytes)
        {
            foreach (var b in bytes)
            {
                signature = unchecked((signature ^ b) * 1099511628211);
            }
        }
        Hash(BitConverter.GetBytes(joints.Length));
        for (int i = 0; i < joints.Length; ++i)
        {
            int parent = parents[joints[i]];
            for (int depth = 0; parent >= 0 && bone[parent] < 0; ++depth)
            {
                if (depth >= nodes.Length)
                {
                    throw new InvalidDataException("Cyclic glTF joint hierarchy.");
                }
                parent = parents[parent];
            }
            hierarchy[i] = parent < 0 ? -1 : bone[parent];
            Hash(BitConverter.GetBytes(hierarchy[i] + 1));
            if (nodes[joints[i]].TryGetProperty("name", out var name))
            {
                Hash(Encoding.UTF8.GetBytes(name.GetString()!));
            }
            Hash([0]);
        }
        var channels = clip.GetProperty("channels").EnumerateArray()
            .Select(channel => new Track(gltf, clip.GetProperty("samplers")[channel.GetProperty("sampler").GetInt32()],
                channel.GetProperty("target"))).ToArray();
        if (channels.Length == 0)
        {
            throw new InvalidDataException("Empty glTF animation.");
        }
        float duration = channels.Max(track => track.Times[^1]);
        int intervals = Math.Max(checked((int)Math.Ceiling((double)duration * 30)), channels.Max(track => track.Times.Length) - 1);
        if (joints.Length == 0 || joints.Length > ushort.MaxValue || intervals > int.MaxValue / 40 / joints.Length - 2)
        {
            throw new InvalidDataException("The animation exceeds the WebAssembly memory limit.");
        }
        _package.Add(id.ToString(), new Map { { "type", "clip" }, { "offset", Number(assets.Position) },
            { "bones", Number(joints.Length) }, { "frames", Number(intervals + 1) }, { "duration", Number(duration) },
            { "signature", Number(signature) } });
        assets.Write(MemoryMarshal.AsBytes(hierarchy.AsSpan()));
        var rest = nodes.Select(node => new Pose(WorldChunkGeometry.NodeTransform(node))).ToArray();
        var sampled = new Pose[nodes.Length];
        var local = new Pose[joints.Length];
        for (int frame = -1; frame <= intervals; ++frame)
        {
            token.ThrowIfCancellationRequested();
            rest.CopyTo(sampled, 0);
            if (frame >= 0)
            {
                float time = intervals > 0 ? duration * frame / intervals : 0;
                foreach (var track in channels)
                {
                    track.Sample(sampled, time);
                }
            }
            for (int i = 0; i < joints.Length; ++i)
            {
                int joint = joints[i];
                var matrix = sampled[joint].Matrix;
                for (int p = parents[joint]; p >= 0 && bone[p] < 0; p = parents[p])
                {
                    matrix *= sampled[p].Matrix;
                }
                local[i] = new Pose(matrix);
            }
            assets.Write(MemoryMarshal.AsBytes(local.AsSpan()));
        }
    }

    [StructLayout(LayoutKind.Sequential)]
    struct Pose
    {
        internal Vector3 Position;
        internal Quaternion Rotation;
        internal Vector3 Scale;
        internal Pose(Matrix4x4 matrix)
        {
            if (!Matrix4x4.Decompose(matrix, out Scale, out Rotation, out Position) || !float.IsFinite(matrix.GetDeterminant()))
                throw new InvalidDataException("Invalid glTF animation transform.");
        }

        internal readonly Matrix4x4 Matrix => Matrix4x4.CreateScale(Scale) * Matrix4x4.CreateFromQuaternion(Rotation) *
            Matrix4x4.CreateTranslation(Position);
    }

    sealed class Track
    {
        readonly int node;
        readonly string path;
        readonly string mode;
        readonly Vector4[] values;
        internal readonly float[] Times;

        internal Track(Gltf gltf, JsonElement sampler, JsonElement target)
        {
            node = target.GetProperty("node").GetInt32();
            path = target.GetProperty("path").GetString()!;
            mode = sampler.TryGetProperty("interpolation", out var value) ? value.GetString()! : "LINEAR";
            if (path is not ("translation" or "rotation" or "scale") || mode is not ("CUBICSPLINE" or "LINEAR" or "STEP"))
                throw new InvalidDataException($"Unsupported animation channel {path} with {mode}.");
            var input = gltf.GetAccessor(sampler.GetProperty("input").GetInt32(), 1);
            var output = gltf.GetAccessor(sampler.GetProperty("output").GetInt32(), path == "rotation" ? 4 : 3);
            if (input.Type != 5126 || output.Count != (long)input.Count * (mode == "CUBICSPLINE" ? 3 : 1))
                throw new InvalidDataException("Invalid glTF animation sampler.");
            Times = new float[input.Count];
            for (int i = 0; i < input.Count; ++i)
            {
                Times[i] = input.Value(i, 0);
                if (!float.IsFinite(Times[i]) || Times[i] < 0 || i > 0 && Times[i - 1] >= Times[i])
                    throw new InvalidDataException("Invalid glTF keyframe timestamp.");
            }
            values = new Vector4[output.Count];
            for (int i = 0; i < output.Count; ++i)
                values[i] = new(output.Vector(i), output.Width == 4 ? output.Value(i, 3) : 0);
        }

        internal void Sample(Pose[] nodes, float time)
        {
            int index = Array.BinarySearch(Times, time);
            int a = index >= 0 ? index : Math.Max(0, ~index - 1);
            int b = Math.Min(a + 1, Times.Length - 1);
            float dt = Times[b] - Times[a];
            float t = dt > 0 ? Math.Clamp((time - Times[a]) / dt, 0, 1) : 0;
            ref var pose = ref nodes[node];
            var value = values[a];
            if (mode == "CUBICSPLINE")
            {
                float s = 1 - t;
                value = s * s * ((1 + 2 * t) * values[3 * a + 1] + t * dt * values[3 * a + 2]) +
                    t * t * ((1 + 2 * s) * values[3 * b + 1] - s * dt * values[3 * b]);
            }
            else if (mode == "LINEAR")
            {
                if (path == "rotation")
                {
                    pose.Rotation = Quaternion.Slerp(Rotation(value), Rotation(values[b]), t);
                    return;
                }
                value = Vector4.Lerp(value, values[b], t);
            }
            if (path == "rotation")
            {
                pose.Rotation = Rotation(value);
            }
            else if (path == "scale")
            {
                pose.Scale = new(value.X, value.Y, value.Z);
            }
            else
            {
                pose.Position = new(value.X, value.Y, value.Z);
            }

            static Quaternion Rotation(Vector4 v) => Quaternion.Normalize(new(v.X, v.Y, v.Z, v.W));
        }
    }
}
