#nullable enable

using System.Buffers.Binary;
using System.Numerics;
using System.Runtime.InteropServices;
using System.Text.Json;

namespace SailorEditor.Workspace;

internal static class WorldChunkGeometry
{
    [StructLayout(LayoutKind.Sequential)]
    internal readonly record struct Vertex(Vector3 Position, Vector3 Normal, Vector2 Uv, Vector4 Color);
    [StructLayout(LayoutKind.Sequential)]
    internal readonly record struct Influences(ushort X, ushort Y, ushort Z, ushort W, Vector4 Weights);
    internal sealed record Surface(string Material, Vertex[] Vertices, uint[] Indices, Influences[]? Skin = null,
        int MaterialIndex = 0, int MeshIndex = 0, (Vector3 Tangent, Vector3 Bitangent)[]? Tangents = null);

    // Match Math::SafeNormalize when accumulating the glTF triangle directions.
    internal static Vector3 UnitDirection(Vector3 direction)
    {
        const float epsilon = 1.1920929e-7f; // std::numeric_limits<float>::epsilon()
        float lengthSquared = direction.LengthSquared();
        return lengthSquared > epsilon && float.IsFinite(lengthSquared)
            ? direction / MathF.Sqrt(lengthSquared) : Vector3.Zero;
    }

    internal static JsonDocument OpenGltf(string path, out List<ReadOnlyMemory<byte>> buffers)
    {
        const uint jsonChunk = 0x4E4F534A;
        const uint binaryChunk = 0x004E4942;
        var input = File.ReadAllBytes(path);
        ReadOnlyMemory<byte> json = input;
        buffers = [];
        if (Path.GetExtension(path).Equals(".glb", StringComparison.OrdinalIgnoreCase))
        {
            if (input.Length < 12 || ReadUInt(input) != 0x46546C67 ||
                ReadUInt(input.AsSpan(4)) != 2 || ReadUInt(input.AsSpan(8)) != input.Length)
            {
                throw new InvalidDataException("Invalid GLB header.");
            }
            for (int offset = 12; offset < input.Length;)
            {
                if (input.Length - offset < 8)
                {
                    throw new InvalidDataException("Truncated GLB header.");
                }
                int length = checked((int)ReadUInt(input.AsSpan(offset)));
                uint kind = ReadUInt(input.AsSpan(offset + 4));
                offset += 8;
                if (length > input.Length - offset)
                {
                    throw new InvalidDataException("Truncated GLB chunk.");
                }
                if (kind == jsonChunk)
                {
                    json = input.AsMemory(offset, length);
                }
                if (kind == binaryChunk)
                {
                    buffers.Add(input.AsMemory(offset, length));
                }
                offset += length;
            }
        }
        return JsonDocument.Parse(json);
    }

    internal static ReadOnlyMemory<byte> ReadGltfUri(string directory, string? uri)
    {
        if (uri is not null && uri.StartsWith("data:", StringComparison.OrdinalIgnoreCase))
        {
            int separator = uri.IndexOf(',');
            if (separator <= 0 || !uri[..separator].EndsWith(";base64", StringComparison.OrdinalIgnoreCase))
            {
                throw new InvalidDataException("Expected a base64 glTF data URI.");
            }
            return Convert.FromBase64String(uri[(separator + 1)..]);
        }
        return File.ReadAllBytes(ResolveGltfUri(directory, uri));
    }

    internal static string ResolveGltfUri(string directory, string? uri)
    {
        if (string.IsNullOrEmpty(uri) || uri.Contains(':') || Path.IsPathRooted(uri))
        {
            throw new InvalidDataException("GLTF resource must be a contained file.");
        }
        return WorkspacePathPolicy.ResolveOwnedPath(directory, Uri.UnescapeDataString(uri), "glTF resource");
    }

    internal static IReadOnlyList<Surface> Read(string path, Matrix4x4 world, IReadOnlyList<string> materials,
        int meshIndex, bool flipUv, CancellationToken cancellationToken, Action<Gltf>? prepareAnimation = null)
    {
        using var document = OpenGltf(path, out var buffers);
        var root = document.RootElement;
        if (prepareAnimation == null && (Items(root, "skins").Length != 0 || Items(root, "animations").Length != 0))
        {
            throw new InvalidDataException("Animated or skinned model remains resident.");
        }

        var gltf = new Gltf(path, root, buffers);
        prepareAnimation?.Invoke(gltf);
        var meshes = Items(root, "meshes");
        var nodes = Items(root, "nodes");
        var scenes = Items(root, "scenes");
        var roots = scenes.Length == 0
            ? Enumerable.Range(0, nodes.Length).Except(nodes.SelectMany(node => Items(node, "children"))
                .Select(child => child.GetInt32()))
            : Items(scenes[Integer(root, "scene", 0)], "nodes").Select(node => node.GetInt32());
        var surfaces = new List<Surface>();
        var visiting = new HashSet<int>();
        foreach (var index in roots)
        {
            Visit(index, world);
        }
        if (surfaces.Count == 0)
        {
            throw new InvalidDataException("Model contains no supported triangles.");
        }
        return surfaces;

        void Visit(int index, Matrix4x4 parent)
        {
            cancellationToken.ThrowIfCancellationRequested();
            if (!visiting.Add(index))
            {
                throw new InvalidDataException("Cyclic glTF node hierarchy.");
            }
            var node = nodes[index];
            var matrix = NodeTransform(node) * parent;
            int mesh = Integer(node, "mesh", -1);
            if (mesh >= 0 && (meshIndex < 0 || meshIndex == mesh))
            {
                if (!Matrix4x4.Invert(matrix, out var inverse))
                {
                    throw new InvalidDataException("Node has a singular transform.");
                }
                var normalMatrix = Matrix4x4.Transpose(inverse);
                foreach (var primitive in Items(meshes[mesh], "primitives"))
                {
                    int skin = Integer(node, "skin", -1);
                    surfaces.Add(ReadPrimitive(primitive, matrix, normalMatrix, skin, mesh));
                }
            }
            foreach (var child in Items(node, "children"))
            {
                Visit(child.GetInt32(), matrix);
            }
            visiting.Remove(index);
        }

        Surface ReadPrimitive(JsonElement primitive, Matrix4x4 matrix, Matrix4x4 normalMatrix, int skin, int mesh)
        {
            cancellationToken.ThrowIfCancellationRequested();
            if (Integer(primitive, "mode", 4) != 4 || Items(primitive, "targets").Length != 0 ||
                primitive.TryGetProperty("extensions", out _))
            {
                throw new InvalidDataException("Unsupported glTF primitive remains resident.");
            }
            var attributes = primitive.GetProperty("attributes");
            int material = Integer(primitive, "material", 0);
            if (material < 0 || material >= materials.Count || !Guid.TryParse(materials[material], out _))
            {
                throw new InvalidDataException("Primitive is missing a valid material asset mapping.");
            }

            var positions = gltf.GetAccessor(attributes.GetProperty("POSITION").GetInt32(), 3);
            Influences[]? influences = null;
            if (skin >= 0 || attributes.TryGetProperty("JOINTS_0", out _) || attributes.TryGetProperty("WEIGHTS_0", out _))
            {
                if (prepareAnimation == null || skin < 0 || Attribute("JOINTS_0", 4) is not { } ids ||
                    Attribute("WEIGHTS_0", 4) is not { } weights || ids.Normalized || ids.Type is not (5121 or 5123))
                {
                    throw new InvalidDataException("Invalid or non-static skinned glTF primitive.");
                }
                // glTF skinning replaces the mesh node transform. The skin matrices
                // already include the joints' ancestors, including the armature.
                matrix = world;
                normalMatrix = Matrix4x4.Identity;
                var skeleton = root.GetProperty("skins")[skin];
                int bones = skeleton.GetProperty("joints").GetArrayLength();
                if (bones is < 1 or > ushort.MaxValue)
                {
                    throw new InvalidDataException("Invalid glTF skin joint count.");
                }
                if (skeleton.TryGetProperty("inverseBindMatrices", out var index))
                {
                    var bind = gltf.GetAccessor(index.GetInt32(), 16);
                    if (bind.Type != 5126 || bind.Count != bones)
                    {
                        throw new InvalidDataException("Invalid inverse bind matrices.");
                    }
                }
                influences = new Influences[positions.Count];
                for (int i = 0; i < positions.Count; ++i)
                {
                    var w = new Vector4(weights.Vector(i), weights.Value(i, 3));
                    float sum = Vector4.Dot(w, Vector4.One);
                    if (!float.IsFinite(sum) || sum <= 0 || Vector4.Min(w, Vector4.Zero) != Vector4.Zero)
                    {
                        throw new InvalidDataException("Invalid skin weights.");
                    }
                    ushort Joint(int j) => ids.Value(i, j) < bones ? checked((ushort)ids.Value(i, j)) :
                        throw new InvalidDataException("Joint outside the glTF skin.");
                    influences[i] = new(Joint(0), Joint(1), Joint(2), Joint(3), w / sum);
                }
            }
            var normals = Attribute("NORMAL", 3);
            var tangent = normals.HasValue ? Attribute("TANGENT", 4) : null;
            var tangents = tangent.HasValue ? new (Vector3, Vector3)[positions.Count] : null;
            var uv = Attribute("TEXCOORD_0", 2);
            var color = Attribute("COLOR_0", 3, 4);
            var vertices = new Vertex[positions.Count];
            var indices = primitive.TryGetProperty("indices", out var indexAccessor)
                ? ReadIndices(gltf.GetAccessor(indexAccessor.GetInt32(), 1))
                : Enumerable.Range(0, vertices.Length).Select(index => (uint)index).ToArray();
            if (indices.Length == 0 || indices.Length % 3 != 0 || indices.Any(index => index >= vertices.Length))
            {
                throw new InvalidDataException("Invalid triangle indices.");
            }
            bool mirrored = matrix.GetDeterminant() < 0;
            if (mirrored)
            {
                for (int i = 0; i < indices.Length; i += 3)
                {
                    (indices[i + 1], indices[i + 2]) = (indices[i + 2], indices[i + 1]);
                }
            }

            for (int i = 0; i < vertices.Length; i++)
            {
                if ((i & 4095) == 0)
                {
                    cancellationToken.ThrowIfCancellationRequested();
                }
                var texcoord = uv is { } u ? new Vector2(u.Value(i, 0), u.Value(i, 1)) : Vector2.Zero;
                if (flipUv && uv.HasValue)
                {
                    texcoord.Y = 1 - texcoord.Y;
                }
                var normal = normals?.Vector(i) ?? Vector3.Zero;
                if (tangent is { } source && tangents != null)
                {
                    var t = source.Vector(i);
                    var b = Vector3.Cross(normal, t) * source.Value(i, 3);
                    tangents[i] = (Vector3.TransformNormal(t, matrix), Vector3.TransformNormal(b, matrix));
                }
                vertices[i] = new(
                    Vector3.Transform(positions.Vector(i), matrix),
                    Vector3.TransformNormal(normal, normalMatrix),
                    texcoord,
                    color is { } c ? new(c.Value(i, 0), c.Value(i, 1), c.Value(i, 2), c.Width == 4 ? c.Value(i, 3) : 1) : Vector4.One);
            }
            if (normals is null)
            {
                for (int i = 0; i < indices.Length; i += 3)
                {
                    var a = indices[i];
                    var b = indices[i + 1];
                    var c = indices[i + 2];
                    var face = UnitDirection(Vector3.Cross(vertices[b].Position - vertices[a].Position, vertices[c].Position - vertices[a].Position));
                    vertices[a] = vertices[a] with { Normal = vertices[a].Normal + face };
                    vertices[b] = vertices[b] with { Normal = vertices[b].Normal + face };
                    vertices[c] = vertices[c] with { Normal = vertices[c].Normal + face };
                }
            }
            for (int i = 0; i < vertices.Length; i++)
            {
                var normal = vertices[i].Normal;
                vertices[i] = vertices[i] with { Normal = normal / Math.Max(normal.Length(), 1e-20f) };
            }
            if (ContainsNonFinite(vertices) || (tangents != null && ContainsNonFinite(tangents)))
            {
                throw new InvalidDataException("Nonfinite glTF vertex attribute.");
            }
            return new(materials[material], vertices, indices, influences, material, mesh, tangents);

            Accessor? Attribute(string key, params int[] widths)
            {
                if (!attributes.TryGetProperty(key, out var accessorIndex))
                {
                    return null;
                }
                var accessor = gltf.GetAccessor(accessorIndex.GetInt32(), widths);
                if (accessor.Count != positions.Count)
                {
                    throw new InvalidDataException("glTF attribute counts differ.");
                }
                return accessor;
            }
        }

    }

    internal sealed class Gltf
    {
        internal JsonElement Root { get; }
        readonly JsonElement[] accessors, views;
        readonly List<ReadOnlyMemory<byte>> buffers;

        internal Gltf(string path, JsonElement root, List<ReadOnlyMemory<byte>> data)
        {
            Root = root;
            buffers = data;
            foreach (var buffer in Items(root, "buffers").Skip(buffers.Count))
            {
                buffers.Add(ReadGltfUri(Path.GetDirectoryName(path)!, buffer.GetProperty("uri").GetString()));
            }
            accessors = Items(root, "accessors");
            views = Items(root, "bufferViews");
        }

        internal Accessor GetAccessor(int index, params int[] widths)
        {
            var accessor = accessors[index];
            if (accessor.TryGetProperty("sparse", out _) || !accessor.TryGetProperty("bufferView", out var viewIndex))
            {
                throw new InvalidDataException("Sparse or implicit glTF accessor remains resident.");
            }
            var view = views[viewIndex.GetInt32()];
            if (view.TryGetProperty("extensions", out _))
            {
                throw new InvalidDataException("Compressed glTF accessor remains resident.");
            }
            int type = accessor.GetProperty("componentType").GetInt32();
            int size = type switch { 5120 or 5121 => 1, 5122 or 5123 => 2, 5125 or 5126 => 4,
                _ => throw new InvalidDataException("Unsupported accessor component type.") };
            int width = accessor.GetProperty("type").GetString() switch { "SCALAR" => 1, "VEC2" => 2, "VEC3" => 3, "VEC4" => 4, "MAT4" => 16, _ => 0 };
            int count = accessor.GetProperty("count").GetInt32();
            int stride = Integer(view, "byteStride", size * width);
            int viewOffset = Integer(view, "byteOffset", 0);
            int viewLength = view.GetProperty("byteLength").GetInt32();
            int offset = Integer(accessor, "byteOffset", 0);
            var buffer = buffers[Integer(view, "buffer", 0)];
            if (!widths.Contains(width) || count <= 0 || stride < size * width || viewOffset < 0 ||
                viewLength < 0 || (long)viewOffset + viewLength > buffer.Length || offset < 0 ||
                offset + (long)(count - 1) * stride + size * width > viewLength)
            {
                throw new InvalidDataException("glTF accessor exceeds its buffer view.");
            }
            return new(buffer.Slice(viewOffset + offset), type, width, count, size, stride,
                accessor.TryGetProperty("normalized", out var normalized) && normalized.GetBoolean());
        }
    }

    internal static Surface Merge(string material, IReadOnlyList<Surface> parts, Vector3 origin)
    {
        var vertices = new Vertex[parts.Sum(part => part.Vertices.Length)];
        var indices = new uint[parts.Sum(part => part.Indices.Length)];
        int vertexOffset = 0, indexOffset = 0;
        foreach (var part in parts)
        {
            for (int i = 0; i < part.Vertices.Length; i++)
            {
                vertices[vertexOffset + i] = part.Vertices[i] with { Position = part.Vertices[i].Position - origin };
            }
            for (int i = 0; i < part.Indices.Length; i++)
            {
                indices[indexOffset + i] = part.Indices[i] + (uint)vertexOffset;
            }
            vertexOffset += part.Vertices.Length;
            indexOffset += part.Indices.Length;
        }
        return new(material, vertices, indices);
    }

    internal static Surface Reduce(Surface surface, float ratio, float error,
        Func<uint[], Vertex[], int, float, uint[]> simplify)
    {
        var vertices = new List<Vertex>();
        var lookup = new Dictionary<Vertex, uint>();
        uint Map(Vertex vertex)
        {
            if (!lookup.TryGetValue(vertex, out uint value))
            {
                value = (uint)vertices.Count;
                lookup.Add(vertex, value);
                vertices.Add(vertex);
            }
            return value;
        }

        var welded = surface.Indices.Select(index => Map(surface.Vertices[index])).ToArray();
        var output = simplify(welded, vertices.ToArray(), Math.Max(3, (int)(welded.Length * ratio) / 3 * 3), error);
        if (output.Length < 3 || output.Length > welded.Length || output.Length % 3 != 0)
        {
            throw new InvalidDataException("Mesh simplifier returned invalid triangles.");
        }
        var unique = vertices.ToArray();
        vertices.Clear();
        lookup.Clear();
        var indices = output.Select(index => Map(unique[index])).ToArray();
        return surface with { Vertices = vertices.ToArray(), Indices = indices };
    }

    internal static void WriteGlb(string path, IReadOnlyList<Surface> geometry)
    {
        using var binary = new MemoryStream();
        using var data = new BinaryWriter(binary);
        var views = new List<object>();
        var accessors = new List<object>();
        var materials = new List<object>();
        var primitives = new List<object>();
        int Attribute(Surface part, int offset, int width, string type)
        {
            int start = checked((int)binary.Position);
            var values = MemoryMarshal.Cast<Vertex, float>(part.Vertices.AsSpan());
            for (int row = 0; row < part.Vertices.Length; row++)
            {
                for (int axis = 0; axis < width; axis++)
                {
                    data.Write(values[row * 12 + offset + axis]);
                }
            }
            int view = views.Count;
            views.Add(new { buffer = 0, byteOffset = start, byteLength = binary.Position - start, target = 34962 });
            var result = new Dictionary<string, object>
            {
                ["bufferView"] = view, ["componentType"] = 5126, ["count"] = part.Vertices.Length, ["type"] = type,
            };
            if (offset == 0)
            {
                result["min"] = AsArray(part.Vertices.Select(v => v.Position).Aggregate(Vector3.Min));
                result["max"] = AsArray(part.Vertices.Select(v => v.Position).Aggregate(Vector3.Max));
            }
            accessors.Add(result);
            return accessors.Count - 1;
        }
        foreach (var part in geometry)
        {
            var attributes = new Dictionary<string, int>
            {
                ["POSITION"] = Attribute(part, 0, 3, "VEC3"), ["NORMAL"] = Attribute(part, 3, 3, "VEC3"),
                ["TEXCOORD_0"] = Attribute(part, 6, 2, "VEC2"), ["COLOR_0"] = Attribute(part, 8, 4, "VEC4"),
            };
            long start = binary.Position;
            foreach (uint index in part.Indices)
            {
                data.Write(index);
            }
            views.Add(new { buffer = 0, byteOffset = start, byteLength = binary.Position - start, target = 34963 });
            accessors.Add(new { bufferView = views.Count - 1, componentType = 5125, count = part.Indices.Length, type = "SCALAR" });
            primitives.Add(new { attributes, indices = accessors.Count - 1, material = materials.Count, mode = 4 });
            materials.Add(new { name = part.Material });
        }

        byte[] json = JsonSerializer.SerializeToUtf8Bytes(new
        {
            asset = new { version = "2.0", generator = "Sailor world chunks v1" },
            scene = 0, scenes = new[] { new { nodes = new[] { 0 } } }, nodes = new[] { new { mesh = 0 } },
            meshes = new[] { new { primitives } }, materials, accessors, bufferViews = views,
            buffers = new[] { new { byteLength = binary.Length } },
        });
        int padding = (4 - json.Length % 4) % 4;
        using var output = File.Create(path);
        using var glb = new BinaryWriter(output);
        glb.Write(0x46546C67u);
        glb.Write(2u);
        glb.Write(checked((uint)(28 + json.Length + padding + binary.Length)));
        glb.Write(json.Length + padding);
        glb.Write(0x4E4F534Au);
        glb.Write(json);
        for (int i = 0; i < padding; i++)
        {
            glb.Write((byte)' ');
        }
        glb.Write((uint)binary.Length);
        glb.Write(0x004E4942u);
        binary.WriteTo(output);
    }

    internal static float[] AsArray(Vector3 value) => [value.X, value.Y, value.Z];
    static uint ReadUInt(ReadOnlySpan<byte> value) => BinaryPrimitives.ReadUInt32LittleEndian(value);
    static int Integer(JsonElement parent, string name, int fallback) =>
        parent.TryGetProperty(name, out var value) ? value.GetInt32() : fallback;
    static JsonElement[] Items(JsonElement parent, string name) =>
        parent.TryGetProperty(name, out var value) ? value.EnumerateArray().ToArray() : [];
    static uint[] ReadIndices(Accessor accessor) =>
        Enumerable.Range(0, accessor.Count).Select(accessor.Index).ToArray();

    static bool ContainsNonFinite<T>(T[] attributes) where T : unmanaged
    {
        foreach (float value in MemoryMarshal.Cast<T, float>(attributes.AsSpan()))
        {
            if (!float.IsFinite(value))
            {
                return true;
            }
        }
        return false;
    }

    internal static Matrix4x4 NodeTransform(JsonElement node)
    {
        float[] Read(string name, float[] fallback) =>
            node.TryGetProperty(name, out var value) ? value.EnumerateArray().Select(x => x.GetSingle()).ToArray() : fallback;
        if (node.TryGetProperty("matrix", out _))
        {
            var m = Read("matrix", []);
            return new(m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7],
                m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]);
        }
        return Transform(Read("translation", [0, 0, 0]), Read("rotation", [0, 0, 0, 1]), Read("scale", [1, 1, 1]));
    }

    internal static Matrix4x4 Transform(float[] p, float[] r, float[] s)
    {
        var quaternion = new Quaternion(r[0], r[1], r[2], r[3]);
        if (quaternion.LengthSquared() < 1e-15f)
        {
            throw new InvalidDataException("Invalid zero quaternion.");
        }
        return Matrix4x4.CreateScale(s[0], s[1], s[2]) *
            Matrix4x4.CreateFromQuaternion(Quaternion.Normalize(quaternion)) * Matrix4x4.CreateTranslation(p[0], p[1], p[2]);
    }

    internal readonly record struct Accessor(ReadOnlyMemory<byte> Bytes, int Type, int Width, int Count, int Size, int Stride, bool Normalized)
    {
        internal uint Index(int i)
        {
            var data = Bytes.Span[(i * Stride)..];
            return Type switch
            {
                5121 => data[0], 5123 => BinaryPrimitives.ReadUInt16LittleEndian(data),
                5125 => ReadUInt(data), _ => throw new InvalidDataException("Indices must use an unsigned integer type."),
            };
        }

        internal float Value(int i, int field)
        {
            var data = Bytes.Span[(i * Stride + field * Size)..];
            return Type switch
            {
                5120 => Normalized ? Math.Max((sbyte)data[0] / 127f, -1) : (sbyte)data[0],
                5121 => Normalized ? data[0] / 255f : data[0],
                5122 => Normalized ? Math.Max(BinaryPrimitives.ReadInt16LittleEndian(data) / 32767f, -1) : BinaryPrimitives.ReadInt16LittleEndian(data),
                5123 => Normalized ? BinaryPrimitives.ReadUInt16LittleEndian(data) / 65535f : BinaryPrimitives.ReadUInt16LittleEndian(data),
                5125 => Normalized ? ReadUInt(data) / (float)uint.MaxValue : ReadUInt(data),
                5126 => BinaryPrimitives.ReadSingleLittleEndian(data),
                _ => throw new InvalidDataException("Invalid attribute component type."),
            };
        }
        internal Vector3 Vector(int i) => new(Value(i, 0), Value(i, 1), Value(i, 2));
    }
}
