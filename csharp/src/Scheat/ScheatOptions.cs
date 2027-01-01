// Copyright (c) 2026 Taiizor. MIT License.
using System;

namespace Scheat;

/// <summary>Settings for compression.</summary>
public sealed class ScheatOptions
{
    private int _level = ScheatCodec.DefaultLevel, _threads, _frameSize;

    /// <summary>Compression level: 0 (store) to 9 (smallest). Levels 1 to 5 decompress fast; levels 6 to 9 are much
    /// slower in both directions, except for prose and databases at level 6. The default is 5.</summary>
    /// <exception cref="ArgumentOutOfRangeException">The value is not between 0 and 9.</exception>
    public int Level
    {
        get => _level;
        set
        {
            ArgumentOutOfRangeException.ThrowIfLessThan(value, ScheatCodec.MinLevel);
            ArgumentOutOfRangeException.ThrowIfGreaterThan(value, ScheatCodec.MaxLevel);
            _level = value;
        }
    }
    /// <summary>Number of threads; 0 (the default): one per processor. It never changes the output.</summary>
    /// <exception cref="ArgumentOutOfRangeException">The value is negative.</exception>
    public int Threads
    {
        get => _threads;
        set
        {
            ArgumentOutOfRangeException.ThrowIfNegative(value);
            _threads = value;
        }
    }
    /// <summary>Look inside PDF, ZIP, PNG, JPEG and other compressed data. The default is <see langword="true"/>.</summary>
    public bool Recompress { get; set; } = true;

    /// <summary>Input bytes per frame, up to <see cref="ScheatCodec.MaxFrameSize"/>; 0 (the default): chosen from the
    /// level, see <see cref="ScheatCodec.GetDefaultFrameSize"/>. Frames are independent of each other. Values below 65536
    /// count as 65536.</summary>
    /// <exception cref="ArgumentOutOfRangeException">The value is negative or too large.</exception>
    public int FrameSize
    {
        get => _frameSize;
        set
        {
            ArgumentOutOfRangeException.ThrowIfNegative(value);
            ArgumentOutOfRangeException.ThrowIfGreaterThan(value, ScheatCodec.MaxFrameSize);
            _frameSize = value;
        }
    }
}

/// <summary>Settings for decompression. Set limits when the data comes from someone you do not trust: a small file can
/// legitimately expand to a gigabyte per frame.</summary>
public sealed class ScheatDecompressOptions
{
    private int _threads;
    private long _maxOutput, _maxMemory;

    /// <summary>Number of threads; 0 (the default): one per processor.</summary>
    /// <exception cref="ArgumentOutOfRangeException">The value is negative.</exception>
    public int Threads
    {
        get => _threads;
        set
        {
            ArgumentOutOfRangeException.ThrowIfNegative(value);
            _threads = value;
        }
    }
    /// <summary>Refuse to produce more bytes than this; 0 (the default): no limit.</summary>
    /// <exception cref="ArgumentOutOfRangeException">The value is negative.</exception>
    public long MaxOutput
    {
        get => _maxOutput;
        set
        {
            ArgumentOutOfRangeException.ThrowIfNegative(value);
            _maxOutput = value;
        }
    }
    /// <summary>Refuse frames that need more bytes of memory than this, according to
    /// <see cref="ScheatFrameInfo.Memory"/>, and use fewer threads if necessary to stay near it; 0 (the default): no
    /// limit.</summary>
    /// <exception cref="ArgumentOutOfRangeException">The value is negative.</exception>
    public long MaxMemory
    {
        get => _maxMemory;
        set
        {
            ArgumentOutOfRangeException.ThrowIfNegative(value);
            _maxMemory = value;
        }
    }
}

/// <summary>What the header of a frame says.</summary>
/// <param name="ContentSize">Size of the original data in bytes.</param>
/// <param name="FrameSize">Size of the frame in bytes, header included.</param>
/// <param name="Memory">Memory in bytes needed to decompress with one thread, without the compressed data itself and
/// what the .NET runtime needs.</param>
/// <param name="Level">The level it was written with (informative).</param>
/// <param name="IsArchive">The content is a tar stream that the command line tool made from files or directories.</param>
public readonly record struct ScheatFrameInfo(long ContentSize, long FrameSize, long Memory, int Level, bool IsArchive);
