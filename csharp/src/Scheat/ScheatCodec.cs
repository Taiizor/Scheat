// The public interface.
// Copyright (c) 2026 Taiizor. MIT License.
using System;
using System.IO;
using System.Threading;
using System.Threading.Tasks;

namespace Scheat;

/// <summary>Lossless compression in the Scheat format. The output is byte for byte the same as that of the C, Rust and Go
/// implementations. All members are safe to use from several threads at once.</summary>
public static class ScheatCodec
{
    /// <summary>The lowest level: store without compression.</summary>
    public const int MinLevel = 0;
    /// <summary>The highest level.</summary>
    public const int MaxLevel = 9;
    /// <summary>The level that is used if none is given.</summary>
    public const int DefaultLevel = 5;
    /// <summary>Largest input of one frame. Bigger data is stored as several frames.</summary>
    public const int MaxFrameSize = Frame.FRAME_MAX;
    /// <summary>This many bytes always suffice for <see cref="TryGetFrameInfo"/>.</summary>
    public const int MaxHeaderSize = Frame.HEADER_MAX;

    private const int MIN_FRAME = 65536, MIN_HEADER = 11, STEP = 1 << 20;

    /// <summary>Input bytes per frame if <see cref="ScheatOptions.FrameSize"/> is 0.</summary>
    /// <param name="level">Compression level, 0 to 9.</param>
    /// <returns>The size in bytes.</returns>
    /// <exception cref="ArgumentOutOfRangeException">There is no such level.</exception>
    public static int GetDefaultFrameSize(int level)
    {
        ArgumentOutOfRangeException.ThrowIfLessThan(level, MinLevel);
        ArgumentOutOfRangeException.ThrowIfGreaterThan(level, MaxLevel);
        return Frame.DefaultSize(level);
    }

    /// <summary>Reads the header of the frame at the start of <paramref name="data"/>.</summary>
    /// <param name="data">The compressed data, or at least its first <see cref="MaxHeaderSize"/> bytes.</param>
    /// <param name="info">Receives the content of the header.</param>
    /// <returns><see langword="false"/> if there is no complete and valid header.</returns>
    public static bool TryGetFrameInfo(ReadOnlySpan<byte> data, out ScheatFrameInfo info)
    {
        if (data.IsEmpty || Frame.GetHeader(data, out Header h) != ScheatErrorCode.None)
        {
            info = default;
            return false;
        }
        info = new ScheatFrameInfo(h.Content, h.Size + h.Body, h.Memory << 20, h.Level, (h.Flags & Frame.F_ARCHIVE) != 0);
        return true;
    }

    // ---------- memory to memory ----------
    /// <summary>Compresses data.</summary>
    /// <param name="data">The data; may be empty.</param>
    /// <param name="options">Settings; <see langword="null"/> for the defaults.</param>
    /// <returns>One or more frames.</returns>
    /// <exception cref="ScheatException">There is not enough memory.</exception>
    public static byte[] Compress(ReadOnlySpan<byte> data, ScheatOptions? options = null)
    {
        options ??= new ScheatOptions();
        int size = FrameSize(options);
        Env e = NewEnv(options.Threads, default);
        Buf o = new();
        try
        {
            do
            {
                ReadOnlySpan<byte> part = data[..Math.Min(size, data.Length)];
                Frame.Compress(e, part.ToArray(), part.Length, options.Level, options.Recompress, 0, o);
                data = data[part.Length..];
            } while (!data.IsEmpty);
            return o.Span.ToArray();
        }
        catch (OutOfMemoryException x)
        {
            throw new ScheatException(ScheatErrorCode.OutOfMemory, x);
        }
    }

    /// <summary>Decompresses one or more concatenated frames.</summary>
    /// <param name="data">The compressed data.</param>
    /// <param name="options">Settings and limits; <see langword="null"/> for the defaults.</param>
    /// <returns>The original data.</returns>
    /// <exception cref="ScheatException">The data is damaged, not in Scheat format, or exceeds a limit.</exception>
    public static byte[] Decompress(ReadOnlySpan<byte> data, ScheatDecompressOptions? options = null)
    {
        options ??= new ScheatDecompressOptions();
        /* check the headers of all frames first */
        long total = 0;
        if (data.IsEmpty) Env.Fail(ScheatErrorCode.Truncated);
        for (ReadOnlySpan<byte> b = data; !b.IsEmpty;)
        {
            Header h = NextHeader(b, options, ref total);
            if (h.Body > b.Length - h.Size) Env.Fail(ScheatErrorCode.Truncated);
            b = b[(h.Size + (int)h.Body)..];
        }
        if (total > Array.MaxLength) Env.Fail(ScheatErrorCode.OutOfMemory);
        try
        {
            byte[] o = GC.AllocateUninitializedArray<byte>((int)total);
            int at = 0;
            while (!data.IsEmpty)
            {
                Frame.GetHeader(data, out Header h);
                byte[] body = data.Slice(h.Size, (int)h.Body).ToArray();
                Frame.Decompress(NewEnv(options, h, default), body, h, new ArraySegment<byte>(o, at, (int)h.Content));
                at += (int)h.Content;
                data = data[(h.Size + body.Length)..];
            }
            return o;
        }
        catch (OutOfMemoryException x)
        {
            throw new ScheatException(ScheatErrorCode.OutOfMemory, x);
        }
    }

    // ---------- streams ----------
    /// <summary>Compresses a stream frame by frame. Both streams stay open.</summary>
    /// <param name="input">Is read to its end.</param>
    /// <param name="output">Receives the frames.</param>
    /// <param name="options">Settings; <see langword="null"/> for the defaults.</param>
    /// <exception cref="ScheatException">There is not enough memory.</exception>
    public static void Compress(Stream input, Stream output, ScheatOptions? options = null)
    {
        ArgumentNullException.ThrowIfNull(input);
        ArgumentNullException.ThrowIfNull(output);
        options ??= new ScheatOptions();
        FrameReader r = new(FrameSize(options));
        Env e = NewEnv(options.Threads, default);
        for (bool first = true; ; first = false)
        {
            while (r.Want() is { Length: > 0 } m)
            {
                int n = input.Read(m.Span);
                if (n <= 0) break;
                r.N += n;
            }
            if (r.N == 0 && !first) return;
            output.Write(CompressFrame(e, r, options).Span);
        }
    }

    /// <summary>Compresses a stream frame by frame. Both streams stay open.</summary>
    /// <param name="input">Is read to its end.</param>
    /// <param name="output">Receives the frames.</param>
    /// <param name="options">Settings; <see langword="null"/> for the defaults.</param>
    /// <param name="cancellationToken">Stops the operation. It is checked between frames and between the parallel jobs of a frame.</param>
    /// <returns>A task that represents the operation.</returns>
    /// <exception cref="ScheatException">There is not enough memory.</exception>
    /// <exception cref="OperationCanceledException">The operation was cancelled.</exception>
    public static async Task CompressAsync(Stream input, Stream output, ScheatOptions? options = null, CancellationToken cancellationToken = default)
    {
        ArgumentNullException.ThrowIfNull(input);
        ArgumentNullException.ThrowIfNull(output);
        options ??= new ScheatOptions();
        FrameReader r = new(FrameSize(options));
        Env e = NewEnv(options.Threads, cancellationToken);
        for (bool first = true; ; first = false)
        {
            while (r.Want() is { Length: > 0 } m)
            {
                int n = await input.ReadAsync(m, cancellationToken).ConfigureAwait(false);
                if (n <= 0) break;
                r.N += n;
            }
            if (r.N == 0 && !first) return;
            Buf o = await Task.Run(() => CompressFrame(e, r, options), cancellationToken).ConfigureAwait(false);
            await output.WriteAsync(o.B.AsMemory(0, o.N), cancellationToken).ConfigureAwait(false);
        }
    }

    /// <summary>Decompresses a stream frame by frame. Both streams stay open. What has been written before an exception is
    /// thrown is correct, but not complete.</summary>
    /// <param name="input">Is read to its end.</param>
    /// <param name="output">Receives the original data.</param>
    /// <param name="options">Settings and limits; <see langword="null"/> for the defaults.</param>
    /// <exception cref="ScheatException">The data is damaged, not in Scheat format, or exceeds a limit.</exception>
    public static void Decompress(Stream input, Stream output, ScheatDecompressOptions? options = null)
    {
        ArgumentNullException.ThrowIfNull(input);
        ArgumentNullException.ThrowIfNull(output);
        options ??= new ScheatDecompressOptions();
        BodyReader r = new(options);
        while (r.Next())
        {
            while (r.Want() is { Length: > 0 } m)
            {
                int n = input.Read(m.Span);
                if (n <= 0) break;
                r.N += n;
            }
            if (r.IsBody) output.Write(DecompressFrame(NewEnv(options, r.H, default), r));
        }
    }

    /// <summary>Decompresses a stream frame by frame. Both streams stay open. What has been written before an exception is
    /// thrown is correct, but not complete.</summary>
    /// <param name="input">Is read to its end.</param>
    /// <param name="output">Receives the original data.</param>
    /// <param name="options">Settings and limits; <see langword="null"/> for the defaults.</param>
    /// <param name="cancellationToken">Stops the operation. It is checked between frames and between the parallel jobs of a frame.</param>
    /// <returns>A task that represents the operation.</returns>
    /// <exception cref="ScheatException">The data is damaged, not in Scheat format, or exceeds a limit.</exception>
    /// <exception cref="OperationCanceledException">The operation was cancelled.</exception>
    public static async Task DecompressAsync(Stream input, Stream output, ScheatDecompressOptions? options = null, CancellationToken cancellationToken = default)
    {
        ArgumentNullException.ThrowIfNull(input);
        ArgumentNullException.ThrowIfNull(output);
        options ??= new ScheatDecompressOptions();
        BodyReader r = new(options);
        while (r.Next())
        {
            while (r.Want() is { Length: > 0 } m)
            {
                int n = await input.ReadAsync(m, cancellationToken).ConfigureAwait(false);
                if (n <= 0) break;
                r.N += n;
            }
            if (!r.IsBody) continue;
            byte[] o = await Task.Run(() => DecompressFrame(NewEnv(options, r.H, cancellationToken), r), cancellationToken).ConfigureAwait(false);
            await output.WriteAsync(o, cancellationToken).ConfigureAwait(false);
        }
    }

    // ---------- details ----------
    private static int FrameSize(ScheatOptions p) => p.FrameSize == 0 ? Frame.DefaultSize(p.Level) : Math.Max(p.FrameSize, MIN_FRAME);
    private static Env NewEnv(int threads, CancellationToken cancel) => new(Math.Min(threads == 0 ? Environment.ProcessorCount : threads, Pool.MAX_THREADS), cancel);

    private static Env NewEnv(ScheatDecompressOptions p, in Header h, CancellationToken cancel)
    {
        Env e = NewEnv(p.Threads, cancel);
        if (p.MaxMemory == 0 || h.Memory == 0) return e;
        return new Env((int)Math.Min(e.Threads, p.MaxMemory / (h.Memory << 20)), cancel); /* every thread needs models of its own */
    }

    /// <summary>Reads a header and checks the limits. total: sum of the content so far.</summary>
    private static Header NextHeader(ReadOnlySpan<byte> b, ScheatDecompressOptions p, ref long total)
    {
        ScheatErrorCode s = Frame.GetHeader(b, out Header h);
        if (s != ScheatErrorCode.None) Env.Fail(s);
        if (h.Body < 8) Env.Corrupt();
        total += h.Content;
        if ((p.MaxOutput != 0 && total > p.MaxOutput) || (p.MaxMemory != 0 && h.Memory << 20 > p.MaxMemory)) Env.Fail(ScheatErrorCode.Limit);
        return h;
    }
    private static Buf CompressFrame(Env e, FrameReader r, ScheatOptions p)
    {
        Buf o = new();
        try
        {
            Frame.Compress(e, r.B, r.N, p.Level, p.Recompress, 0, o);
        }
        catch (OutOfMemoryException x)
        {
            throw new ScheatException(ScheatErrorCode.OutOfMemory, x);
        }
        r.N = 0;
        return o;
    }
    private static byte[] DecompressFrame(Env e, BodyReader r)
    {
        if (r.N < r.H.Body) Env.Fail(ScheatErrorCode.Truncated);
        try
        {
            byte[] o = GC.AllocateUninitializedArray<byte>((int)r.H.Content);
            Frame.Decompress(e, r.B, r.H, o);
            return o;
        }
        catch (OutOfMemoryException x)
        {
            throw new ScheatException(ScheatErrorCode.OutOfMemory, x);
        }
    }

    /// <summary>A buffer that grows while a stream is read into it, so that small inputs stay small in memory and damaged
    /// sizes harmless.</summary>
    private abstract class Reader
    {
        public byte[] B = [];
        public int N;

        /// <summary>Where the next bytes should go, out of <paramref name="size"/> altogether.</summary>
        protected Memory<byte> Room(int size)
        {
            if (N == B.Length && N < size)
            {
                byte[] q = GC.AllocateUninitializedArray<byte>((int)Math.Min(Math.Max(2L * N, STEP), size));
                B.AsSpan(0, N).CopyTo(q);
                B = q;
            }
            return B.AsMemory(N, Math.Min(B.Length, size) - N);
        }
        /// <summary>Where the next bytes should go. Empty: nothing more is needed for now.</summary>
        public abstract Memory<byte> Want();
    }
    private sealed class FrameReader(int size) : Reader
    {
        public override Memory<byte> Want() => Room(size);
    }
    /// <summary>Takes turns reading the header and the body of a frame, never more than that.</summary>
    private sealed class BodyReader(ScheatDecompressOptions options) : Reader
    {
        private readonly byte[] _head = new byte[Frame.HEADER_MAX];
        private bool _reading, _any;
        private long _total;
        /// <summary>The body of the frame H is being read (or was, if <see cref="Reader.Want"/> is empty).</summary>
        public bool IsBody;
        public Header H;

        /// <summary>Goes on with the next header or body once nothing more is wanted or the input ended. False: that was
        /// the last frame.</summary>
        public bool Next()
        {
            if (_reading && !IsBody)
            { /* the header is there */
                if (N == 0 && _any) return false;
                if (N == 0) Env.Fail(ScheatErrorCode.Truncated);
                H = NextHeader(_head.AsSpan(0, N), options, ref _total);
                if (H.Body > Array.MaxLength) Env.Corrupt();
                IsBody = _any = true;
            }
            else IsBody = false;
            _reading = true;
            N = 0;
            return true;
        }
        public override Memory<byte> Want()
        {
            if (IsBody) return Room((int)H.Body);
            /* a header has at least MIN_HEADER bytes; after that go on one by one */
            if (N < MIN_HEADER) return _head.AsMemory(N, MIN_HEADER - N);
            bool more = N < _head.Length && Frame.GetHeader(_head.AsSpan(0, N), out _) == ScheatErrorCode.Truncated;
            return more ? _head.AsMemory(N, 1) : default;
        }
    }
}
